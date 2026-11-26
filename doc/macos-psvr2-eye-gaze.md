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

Close other XR clients and let the on-demand service exit after calibration, or
restart `monado-service`. The next client then uses the new file. Verify with
`--gaze` and let the service reload the file before any further calibration run.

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
