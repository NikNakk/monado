<!--
Copyright 2026, Nick Kennedy

SPDX-License-Identifier: BSL-1.0
-->

# PS VR2 eye gaze on macOS

The macOS PS VR2 driver supports `XR_EXT_eye_gaze_interaction` using the
headset's gaze interface.

The gaze USB interface is provisioned by default when available, but the eye
tracker is activated lazily only when an eye/face tracking feature is actually
requested. `PSVR2_GAZE_STREAMS=1` is therefore no longer required for normal
testing.

Set `PSVR2_GAZE_STREAMS=0` before starting `monado-service` if the gaze
capability should be disabled explicitly.

The Sony calibration blob, when available, is read from:

```text
~/Library/Application Support/monado/psvr2/eye_calibration.bin
```

## Guided eye setup in Threshold XR

Open **Headset → Eyes & Lens Fit** with a PS VR2 and right Sense controller.
**Check Lens Fit** shows live lens spacing and, when the headset supplies
valid eye origins and lens geometry, a dot for each eye relative to its own
lens centre. Look at the central cross while making adjustments. The square
marks a provisional target of ±2 mm on each axis. A missing dot means that
eye has no valid sample. The PS VR2 fit scene holds a temporary eye-tracking
reference and sends the offsets to TXR over the existing local Monado IPC
connection.

For a centre reading, look at the cross and pull the right trigger. Once the
reading is held, look around freely to review it. Pull the trigger again after
adjusting the fit. The held lens spacing and offsets belong to the same capture.

**Live Gaze Fit** uses a separate five-target sequence to learn how the reported
eye offsets change with head-relative gaze. Keep the headset and dial steady
and follow the cross with your eyes. The live view subtracts the estimated gaze
effect within the measured range. Outside that range, or after a large dial
change, it shows the centre reading until you look back or measure again.
The correction is session-local and depends on having usable OpenXR gaze and
two valid eye readings.

To verify the readings, select **Set Reference** in TXR with both eyes
visible, then try two small adjustments while looking at the cross:

1. Turn the lens dial slightly. Lens spacing should change and the two
   horizontal offsets should move in opposite directions.
2. Return the dial to its reference spacing, then gently shift the headset
   sideways or up and down. Both offsets should move together along that
   axis while lens spacing stays steady.

Restore the fit afterward. If one eye remains missing, check fit and try again.
The optional Sony calibration blob can affect which geometry the headset
reports. A saved Monado gaze correction adjusts direction and does not supply
missing eye origins or lens geometry.

**Calibrate Eyes** guides you through nine targets and repeats a target if the
gaze samples are unstable or incomplete. Right Trigger starts the sequence and
saves the correction from the review screen. Options closes setup at any time.
**Check Gaze** shows a marker for the current combined gaze direction so you can
verify where it lands on the reference marks. The macOS driver reloads the
saved correction while eye tracking is active. Only the fitted correction is
persisted.

For command-line use, run the installed `psvr2-openxr-test` with the matching
Monado runtime manifest and `--eye-setup ipd`, `--eye-setup ipd-live`, `--eye-setup calibrate`, or
`--eye-setup verify`. The helper opens the same headset scene and reports progress
on stdout. It uses a locally installed OpenXR loader or the path in
`PSVR2_OPENXR_LOADER`.

## Visual gaze test

```sh
XR_RUNTIME_JSON="$PWD/build/arm64/openxr_monado-dev.json" \
./build/arm64/src/xrt/targets/psvr2_openxr_test/psvr2-openxr-test --gaze
```

A yellow marker is rendered 2 m along the gaze ray returned through the standard
OpenXR eye-gaze interaction profile.

## User calibration

Run:

```sh
XR_RUNTIME_JSON="$PWD/build/arm64/openxr_monado-dev.json" \
./build/arm64/src/xrt/targets/psvr2_openxr_test/psvr2-openxr-test --gaze-calibrate
```

The calibration is deliberately expressed in eye/head coordinates rather than
world coordinates:

- each target is rendered 2 m away at a known yaw/pitch relative to the current
  VIEW pose;
- gaze is sampled by locating the gaze action space relative to VIEW space;
- ordinary head motion therefore cancels out of the calibration;
- nine targets cover centre, horizontal/vertical extrema and four diagonals;
- each target has a 0.9 s settling period followed by a 1.2 s capture period;
- the median measured yaw/pitch at each target is used to reject transient
  samples and saccades;
- separate least-squares linear fits solve yaw and pitch gain plus offset.

The target is blue while settling and green while samples are being captured.

The result is saved to:

```text
~/Library/Application Support/monado/psvr2/gaze_user_calibration.txt
```

Format:

```text
PSVR2_GAZE_USER_CALIBRATION_V1 <yaw_gain> <yaw_offset_deg> <pitch_gain> <pitch_offset_deg>
```

On macOS the driver rereads the correction on its gaze-control cadence.
If you are running an older Monado build, let the service exit or restart it
before running `--gaze` or calibrating again.

If a calibration file already exists, the calibration app fits the residual
error in the currently reported OpenXR gaze and composes that residual transform
with the saved transform. This makes repeated calibration a refinement rather
than a double application.

The 26 November 2026 diagnostic fix converts the right-positive OpenXR yaw
residual into the saved format's left-positive driver offset. Older diagnostic
builds applied the yaw residual in the wrong direction and could amplify a
horizontal error on successive runs. If a calibration from an older build
drifts, move `gaze_user_calibration.txt` aside, let the service exit, and run the
rebuilt diagnostic. The saved format and driver convention are the same.

With synthetic gaze data, the old calculation misses the targets. The fixed
calculation converges for left and right biases with and without a prior, and
a second fit after loading the first result preserves the coefficients.
On-headset confirmation is pending. The affected install also logged that
`eye_calibration.bin` was absent, which can independently affect gaze quality.

Temporary environment overrides remain available and take precedence over the
saved file:

```sh
PSVR2_GAZE_YAW_GAIN
PSVR2_GAZE_YAW_OFFSET_DEG
PSVR2_GAZE_PITCH_GAIN
PSVR2_GAZE_PITCH_OFFSET_DEG
```

For reliable automatic calibration, leave those overrides unset.


## Eye tracking versus eye-tracked foveation

Public gaze interaction and eye-tracked foveation are intentionally separate
capabilities.

`XR_EXT_eye_gaze_interaction` exposes a gaze pose to an application through an
OpenXR action. It is appropriate for applications that genuinely need gaze
input.

`XR_META_foveation_eye_tracked` does not require that public gaze action. In
the foveation path Monado acquires the same underlying eye-tracking feature
privately, creates an internal XRT gaze space, and converts gaze to the two
standardized per-eye NDC foveation centres.

An application using eye-tracked foveation therefore does not automatically
gain access to a gaze ray.

See [OpenXR foveation architecture on macOS](macos-openxr-foveation.md) for the
full policy/privacy design and
[PS VR2 gaze-driven foveation](macos-psvr2-gaze-foveation.md) for diagnostic
commands.
