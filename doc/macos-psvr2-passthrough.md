<!--
Copyright 2026, Nick Kennedy

SPDX-License-Identifier: BSL-1.0
-->

# PS VR2 passthrough on macOS

## System camera view on WSI

Enable `PSVR2_CAMERA_STREAMS=1`, `XRT_MACOS_WSI_PASSTHROUGH=1` and
`XRT_MACOS_SYSTEM_PASSTHROUGH=1` in the Monado service environment and reload
the service. Double-press the PS VR2 function button within 450 ms to switch
between the active app and the camera-only view. The app can be launched
directly if it uses Monado, and it can keep submitting frames while hidden.
The WSI display host switches to a service-rendered camera view once a fresh
stereo pair is ready. If camera frames stall, the host restores the app view.
The service's idle exit policy still applies.

The driver supplies a count of activation gestures. Other camera-equipped
headsets can implement the same hook with a device-appropriate control. For
desktop testing with `SIMULATED_DESKTOP=1` and `QWERTY_ENABLE=1`, press P to
toggle the simulated room.

The 11 December 2026 MoltenVK simulation switched in both directions with a
service-rendered client and with a hosted client whose process was suspended
after its first visible frame. Both clients ran the ordinary diagnostic scene
without submitting a passthrough layer. PS VR2 button timing and Game Mode
handoff still need a headset run.

The macOS PS VR2 port has an experimental camera-backed implementation of
`XR_FB_passthrough`.

This path is designed for a stock PS VR2 headset. It does **not** require the
headset jailbreak used by some PSVR2Toolkit features such as headset vibration.

## Data path

```text
PS VR2 front cameras
  interface 6 / endpoint 0x87
  mode 0x10
  "VI" + 256 byte header
  two 1024x1016 BC4 planes
          |
          v
PS VR2 driver
  XRT_FORMAT_BC4 frames
  left/right xrt_frame_sink
          |
          v
macOS main compositor
  latest camera frames
  BC4 MTLTextures
          |
          v
XR_FB_passthrough layer state
  OpenXR -> IPC -> multi compositor -> native compositor
          |
          v
final Metal presentation pass
  camera background
  optional application compositor image over camera
          |
          v
CAMetalLayer / PS VR2
```

The camera transport and initial projection model follow the stock-headset path
validated by [GAV PSVR2 Player for macOS](https://github.com/NikNakk/gav-psvr2-player-mac).

## Enabling the camera stream

The camera stream is opt-in because two 1024x1016 BC4 images at about 60 Hz are
not needed for ordinary VR rendering:

```sh
export PSVR2_CAMERA_STREAMS=1
```

When `monado-service` is started on demand by launchd, set the variable in the
launchd environment before starting the service:

```sh
launchctl setenv PSVR2_CAMERA_STREAMS 1
```

Unset it later with:

```sh
launchctl unsetenv PSVR2_CAMERA_STREAMS
```

## Diagnostic application

Camera only:

```sh
PSVR2_CAMERA_STREAMS=1 \
XR_RUNTIME_JSON="$PWD/build/arm64/openxr_monado-dev.json" \
./build/arm64/src/xrt/targets/psvr2_openxr_test/psvr2-openxr-test \
  --passthrough-only
```

Passthrough behind the normal diagnostic scene:

```sh
PSVR2_CAMERA_STREAMS=1 \
XR_RUNTIME_JSON="$PWD/build/arm64/openxr_monado-dev.json" \
./build/arm64/src/xrt/targets/psvr2_openxr_test/psvr2-openxr-test \
  --passthrough
```

Both modes use the real `XR_FB_passthrough` API. They are not private
compositor debug switches.

## Experimental calibrated projection (2026-10-08)

`XRT_MACOS_PASSTHROUGH_CALIBRATION` selects a transferred, versioned calibration
file. The presenter applies calibrated lens distortion and camera-to-head
rotation to its optical rays. This is a rotation-only mapping at infinity;
the user visually confirmed camera-only and blended-scene service compositing
on 2026-10-08.
After rotational correction, the user confirmed the default configuration on
2026-10-09 and reports that latency feels fine. Measured head alignment, edge
coverage and formal latency measurements remain later follow-up work.
See the [candidate and headset commands](macos-psvr2-passthrough-calibration.md#experimental-transferred-runtime-mapping-2026-10-08).
Set the path in the service and, for client compositing, the client environment.
Invalid files warn and use the approximate mapping. Unset keeps the default.

## Initial projection model

The first implementation deliberately uses the simple model already proven by
GAV rather than blocking on complete PS VR2 camera calibration.

The compositor generates a per-eye UV map once from the HMD driver's existing
`compute_distortion()` callback. It recovers the output ray from the green
channel and maps that ray into the camera image with an equidistant fisheye
model.

Defaults:

- camera FOV: 150 degrees;
- stereo convergence: 0.100 image widths;
- brightness multiplier: 1.60.

They can be adjusted without rebuilding:

```sh
export XRT_MACOS_PASSTHROUGH_FOV_DEG=150
export XRT_MACOS_PASSTHROUGH_CONVERGENCE_MILLI=100
export XRT_MACOS_PASSTHROUGH_BRIGHTNESS_PERCENT=160
```

## What is implemented

- stock-headset BC4 camera acquisition;
- left/right frame delivery without CPU decompression;
- `XR_FB_passthrough` extension exposure on Apple builds;
- passthrough create/start/layer/resume lifecycle;
- passthrough layer state through IPC and the multi compositor;
- final Metal camera rendering;
- camera-only and camera-behind-application modes;
- capability reporting only on devices with a passthrough camera hook.

## What is not yet implemented

The current result is an experimental room-view implementation, not yet a
geometrically calibrated MR camera system.

Remaining work includes:

- measure camera timing and improve exposure-pose association (camera-only and
  blended service compositing, plus blended hosted compositing, are visually confirmed);
- associate camera frames with hardware timestamps and head poses;
- camera reprojection / late correction;
- robust stream restart if camera delivery stalls;
- passthrough style/color-map controls;
- projected passthrough and depth-aware MR occlusion;
- calibrated stereo reconstruction where appropriate;
- application/shell UX such as double-pressing the HMD function button.

GAV's double-press behaviour is application logic: two function-button clicks
within its timeout toggle the camera view. Once the runtime path is validated,
SwiftXRShell can implement the same interaction while keeping applications on
standard OpenXR.

## Validation and calibration plan, 2026-10-08

The API is exposed to applications through `XR_FB_passthrough`, but a visible
PS VR2 camera-plus-scene hardware result was still pending when this plan
was written; it is now visually confirmed below. Extension enumeration and successful lifecycle calls alone
are insufficient. PS VR2 currently advertises only the `Opaque` environment
blend mode (`psvr2.c`); selecting `AlphaBlend` in hello_xr is therefore not the
passthrough test. FB passthrough submits a camera layer beneath a projection
layer whose background is transparent. The native diagnostic's `--passthrough`
mode exercises this path; `--passthrough-only` isolates camera delivery.

First run those two modes with cameras enabled in the service environment,
then repeat with client-hosted compositing. Record the exact build, session
lifecycle, visible camera image, virtual-object opacity, head motion and
teardown. Audit unsupported purposes/style requests before describing the
implementation as a complete FB passthrough implementation. Automatic room
view for arbitrary opaque applications is not implemented.

Recommended calibration sequence:

1. Record the actual mode-0x10 BC4 stereo images used for passthrough, including
   native dimensions, crop/orientation, frame sequence, hardware timestamps and
   HMD poses. Do not assume the mode-4 512x508 tracking calibration can be scaled
   into the 1024x1016 passthrough images without validating their correspondence.
2. Reuse the existing printed ChArUco target and offline tooling, adapting the
   dataset reader to this stereo mode. Measure the printed square size. Capture
   synchronized pairs across the image, at varied distances and board tilts.
3. Fit each fisheye camera's intrinsics/distortion, then stereo extrinsics;
   check withheld views and epipolar residuals, not only fitting error. OpenCV's
   [fisheye model and stereo calibration](https://docs.opencv.org/4.13.0/db/d58/group__calib3d__fisheye.html)
   provide the underlying operations already used by the calibration workflow.
4. Solve and verify camera-to-head alignment against timestamped SLAM poses,
   with explicit coordinate conventions. Replace the FOV/convergence UV map
   with calibrated camera rays projected from each eye. Camera and eye centres
   differ: calibration alone cannot remove near-field parallax at every depth.
5. Measure camera age and time alignment, then add rotational late correction.
   Positional reprojection and near-field occlusion need scene depth or a
   declared reference plane; they are later work.

Keep calibration per headset and versioned, and retain the current approximate
path as an explicitly experimental fallback until the calibrated path passes
stationary and moving-head checks.

The [step-by-step ChArUco capture guide](macos-psvr2-passthrough-calibration.md)
includes the tooling audit, existing mode-4/0x10 correspondence evidence, live
USB-session commands, and the remaining solve/runtime work (2026-10-08).


## Calibrated camera-only result, 2026-10-08

The user reports the calibrated image looks good with `--passthrough-only`,
service compositing and source commit `c0c24f1a0`. They perceive slightly more
lag than they remember on PS5; this is subjective, not a measured comparison.
The BC4 path currently timestamps USB receipt and uses a static UV map without
camera-pose late reprojection. Measure timing and establish exposure-pose
association next; retain the geometry result and keep blended-scene/hosted
validation separate. See the [detailed record](macos-psvr2-passthrough-calibration.md#calibrated-camera-only-image-visually-confirmed-2026-10-08).


## Calibrated blended-scene result, 2026-10-08

The follow-up `--passthrough` run with service compositing also received the
user's “Works well” confirmation. Both native diagnostic camera modes are now
visually confirmed. Hosted compositing and latency work remain separate; see
[the detailed record](macos-psvr2-passthrough-calibration.md#calibrated-blended-scene-visually-confirmed-2026-10-08).


## Calibrated hosted result, 2026-10-08

The user also reports “All good” with `--passthrough`,
`XRT_MACOS_CLIENT_COMPOSITOR=1` and the same calibration file in the client.
This confirms the native diagnostic's camera sharing and calibrated blended
rendering through hosted compositing. The previously reported lag remains an
unmeasured timing/reprojection issue. See the [detailed record](macos-psvr2-passthrough-calibration.md#calibrated-hosted-blended-scene-visually-confirmed-2026-10-08).


## Camera rotation correction (hosted hardware confirmed), 2026-10-08

The camera background now enables rotational reprojection by default when a
valid calibration is loaded; `XRT_MACOS_PASSTHROUGH_ROTATION=0` disables it.
Both compositor modes automatically look for a serial-bound calibration in
Monado's user config at `psvr2/passthrough.json`. It uses camera header timing and the virtual
scene's exact timewarp head orientation. This targets the reported separation
between camera and virtual details during head rotation; translation remains
deferred. Static calibrated passthrough remains the fallback for unavailable
timing or tracking. The user confirmed camera/virtual alignment during yaw,
pitch and roll with hosted compositing at `3d6f136e5`, then requested these defaults.
See the [implementation and launchd check](macos-psvr2-passthrough-calibration.md#opt-in-camera-rotational-reprojection-2026-10-08).

## Simultaneous Sense mode-4 camera delivery (2026-10-25)

A guided-survey wearer run exposed a missing source path: mode-4 frames reached
the optical tracker but never the passthrough sinks. The driver now converts the
lower pair into the existing BC4 transport while keeping Sense's mode 4 active.
The path runs only for an attached passthrough consumer. Pixel/delivery/lifetime
tests pass; simultaneous camera image, alignment and tracking quality still need
hardware validation. See [the source diagnosis and limits](macos-pssense-controller-survey.md#version-3-mode-4-passthrough-and-options-reset).

With `PSVR2_LED_DETECTOR_BLOBS` (a 6DoF default), Sense tracking does not need
mode 4, and `PSVR2_CAMERA_MODE=16` gives native passthrough alongside it; the
detector stream then owns exposure timing. The user confirmed this on 25 October. See
[version 4](macos-pssense-controller-survey.md#version-4-mode-16-passthrough-with-detector-tracking).

## Near-object swim during head rotation (2026-10-25)

With Sense tracking verified world-stable during head turns, the user sees
fixed hands move slightly in the passthrough image as the head rotates. This is
the expected limit of the rotation-only mapping at infinity: the lower cameras
are several centimetres ahead of and below the eyes, so the camera ray to a
nearby point differs from the eye ray by an amount that changes with where the
point sits in the view. The installed calibration's translations (about 10 cm
forward, 2 cm down; hand-eye translation not trusted in the source) predict a
few degrees at 0.45 m and under about 1° beyond 3 m. The next step is an opt-in
fixed-depth reprojection: intersect each eye ray with a sphere at a chosen
distance and project that point from the camera centre, then compare
infinity with about 0.5 m and 1 m.

`XRT_MACOS_PASSTHROUGH_DEPTH_MM` now implements this as an opt-in (default 0,
infinity). Each optical eye ray meets a sphere of the given radius around its
eye; the map stores the direction to that point from the calibrated camera
centre, which the existing GPU rotation then uses unchanged. The camera
translation is therefore taken at the display pose rather than the capture
pose, an error of roughly translation × rotation during capture-to-display
latency divided by depth: under 1° for fast turns at 0.5 m. The eye positions
use the headset IPD at map creation. Rays whose point would be level with or
behind the camera are masked. Built into both the Metal and Vulkan presenters,
with unit tests; the comparison of infinity, 2 m, 1 m and 0.5 m on the headset
is prepared in `20261025-depth-hold-v4/commands.txt` and is pending.

### Fixed-depth headset comparison (25 October 2026)

User-operated, working tree over `0daaffc4a`, `20261025-depth-hold-v4`
(client compositing, mode 16, `--generic-controller --passthrough`): depths 0
(infinity), 2 m, 1 m and 0.5 m, each confirmed in its client log. Hands swam
less at the smaller depths, but the room looked worse, most of all at 0.5 m.
The user prefers infinity overall. The default stays 0 (infinity);
`XRT_MACOS_PASSTHROUGH_DEPTH_MM` remains an opt-in for close-range work.
