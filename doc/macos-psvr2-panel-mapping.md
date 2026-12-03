<!--
Copyright 2026, Nick Kennedy

SPDX-License-Identifier: BSL-1.0
-->

# PS VR2 calibrated panel luminance on macOS

## Status (3 December 2026)

For now, the standard transfer curve (LUT) macOS applies to the headset looks
acceptable for both 8-bit and 10-bit output, so no panel profile is needed
by default. The calibrated mapping below stays an opt-in experiment
(`XRT_MACOS_PANEL_PROFILE`), and the probe patterns are kept for later
measurement. Through-lens photometry and native HDR signalling remain open.

## Prior evidence

- PSVR2Toolkit's v0.1.3 notes say the removed `enableHDR10` option enabled
  10-bit colour. The authors identified HDR EDID metadata and SteamVR PQ
  handling as unresolved. [PSVR2Toolkit release notes](https://github.com/BnuuySolutions/PSVR2Toolkit/releases/tag/v0.1.3)
- CoolGabek reported washed-out output and no clear panel luminance gain
  following attempts involving native HDR signaling and an EDID change.
  The subsequent indirect Monado experiment mapped Forza Horizon 5's HDR
  content into the headset's existing response with Windows HDR disabled for
  the headset. The author reported visible highlight separation from a
  100-nit reference, with early colour and latency limitations. The later
  Phoenix update demonstrated flatscreen HDR content in SteamVR Theater on the
  author's Windows 11 and NVIDIA setup. These are first-person results and do
  not establish native HDR for PC VR games or PS5 panel-mode parity.
  [Native signaling attempts](https://www.reddit.com/r/PSVR2onPC/comments/1vh8zt0/enabling_hdr_functionality_in_pc_psvr2/)
  · [Monado result](https://www.reddit.com/r/PSVR2onPC/comments/1vil0jv/i_finally_got_actual_hdr_game_output_working_on/)
  · [Phoenix Theater update](https://www.reddit.com/r/PSVR2onPC/comments/1w15hws/phoenix_hdr_is_finally_working_in_steamvr_theater/)
- The author's eight neutral samples match the reported table. A black- and
  white-anchored log fit gives gamma 2.132 for that dataset, with a maximum
  residual of 5.21 cd/m². The endpoints were 0.017 and 215.3 cd/m² at one fixed
  brightness setting. The data establish neither our headset's curve nor the
  original test's brightness setting. The runtime ships with no profile.
  [Original panel measurements](https://www.reddit.com/r/HDR_Den/comments/1vittjf/trying_to_bring_proper_hdr_to_psvr2_on_pc_i/)
- The DP-AUX emulator author describes correcting EDID and DSC reporting before
  a headset firmware update. The README lists HDR as a possible application.
  [DP-AUX emulator README](https://github.com/JX5S/DP_aux_emulator#status-as-of-june-2024)

## macOS output path

The [initial probe](macos-remote-layer-hosting.md#ps-vr2-color-and-hdr-probe)
presented packed 10-bit SDR drawables on the PS VR2 at 90 Hz. Offscreen readback
and the visible smoother ramp confirm an improvement at the drawable and
through the lens, respectively. The EDID advertises 10-bit input, and the
installed KK driver exposes both packed Vulkan 10-bit formats for sRGB WSI.
The default Monado graphics WSI path currently selects an 8-bit sRGB
attachment. The actual DisplayPort stream bit depth remains unverified.
Capture the active DP stream attributes or use a link analyser to resolve it.

The mapped path uses a BGR10A2Unorm drawable tagged sRGB with EDR off.
sRGB swapchain textures decode on sample, and Monado's graphics distortion pass
writes linear RGB into an FP16 Vulkan attachment. The native Metal final pass
reads the corresponding MTLTexture and writes calibrated code values once.
The UNORM attachment applies no hardware sRGB encoding. WindowServer still
receives a tagged surface and can convert from sRGB to the display profile
and output encoding. Calibrate the tagged path end to end rather than assume
that drawable codes are the codes on the wire. Keep the display profile,
connection, refresh rate and brightness fixed between profile fitting and use.

The original EDR probe used FP16 extended-linear sRGB. The headset remained at
1.0 potential and current EDR headroom, and a wearer saw no obvious change in
the fixed patch. The built-in display control reached 2.0. The headset EDID
contained no HDR Static Metadata block. The probe now also has a packed
BT.2100 PQ test with EDR requested to exercise Apple's other documented
input path. Neither test forces the transport into HDR10. A DisplayPort
capture and measured luminance are needed to distinguish macOS tone mapping
from an actual change of headset mode. [Apple's PQ Metal path](https://developer.apple.com/documentation/metal/using-color-spaces-to-display-hdr-content)
· [ITU-R BT.2100](https://www.itu.int/rec/R-REC-BT.2100)

## Measure and fit a profile

Use a through-lens colorimeter or spectroradiometer with stable positioning,
a fixed headset brightness, and the same eye, refresh rate, display profile
and patch geometry for each set of readings. Record firmware, display mode,
eye, exact brightness setting and meter. Start at 90 Hz. Repeat at low, medium
and high brightness, then at 120 Hz if used. Include black, peak, several
near-black steps and repeated samples. Recheck white at the end of each sweep
and with a different illuminated area if you want to quantify drift or
area-dependent limiting. Use the same small patch and black surround for
comparisons to the probe.

The probe leaves the USB brightness control alone. Set brightness through an
existing headset control or the service's `PSVR2_DEFAULT_BRIGHTNESS` setting.
The driver truncates the normalized value to a 0–31 device setting. Record
that setting and verify it after any service restart or headset power cycle.

```sh
probe=build/arm64/src/xrt/targets/macos_layer_host_probe/macos-layer-host-probe
"$probe" --list-displays
"$probe" --color-pattern panel-measure --panel-code 0.5 --display 1 --seconds 30
```

Run one requested code per reading from 0 to 1. The probe logs the quantized
10-bit code. Put the drawable input code (integer divided by 1023) and the
meter reading in a CSV with columns `code,nits`, one file per setting. For
colour calibration also measure the neutral chromaticity and individual
primaries and secondaries at several levels using the same tagged path. A
future matrix or 3D LUT belongs in linear light before gamut compression,
with near-black and grey neutrality verified independently.

```sh
python3 scripts/macos/fit-psvr2-panel-gamma.py measured.csv \
  --paper-white 80 --source-peak 400 > panel.conf
```

Choose paper white below the **measured** peak. The values above are example
mapping choices. The fitting tool reports residuals in nits for each sample.
The profile fits `black + (peak - black) * code^gamma`. Compare the fitted
curve with held-out samples and use a measured monotonic LUT if one exponent
misses near-black or the shoulder substantially. Profiles are specific to the
conditions of their measurements.

## Compare on the headset

From an unlocked desktop, substitute the listed headset index for `1` and
use the left eye for the fixed patch. Each sequence alternates 1× paper white
with 2×, 1.5× and 1.25× at three-second intervals.

```sh
"$probe" --color-pattern sdr-step --display 1 --seconds 18
"$probe" --color-pattern panel-mapped --panel-profile "$PWD/panel.conf" --display 1 --seconds 18
"$probe" --color-pattern edr-step --display 1 --seconds 18
"$probe" --color-pattern pq-step --display 1 --seconds 18
```

SDR repeats code 1 throughout as a stability control. The calibrated pattern
uses the profile's absolute paper white and shoulder. EDR uses macOS SDR
white as its reference, and PQ requests absolute levels from 100 to 200
cd/m². Compare absolute luminance with a meter, since the modes use different
reference whites.

## Native compositor experiment

In the service environment, use `XRT_MACOS_PRESENTER=native`,
`XRT_COMPOSITOR_COMPUTE=0` and `XRT_MACOS_PANEL_PROFILE=/absolute/path/panel.conf`.
Use the [development service setup](macos-desktop-simulation.md#use) with
`SIMULATED_DESKTOP=1` for a headset-free connection. The opt-in is read at
presenter initialization. The native Metal pass uses the existing wait,
command buffer and scheduled-present path. It adds GPU work, so compare
GPU time and presented intervals at both refresh rates before using it by
default. Camera passthrough is unavailable in the panel-mapping mode.

This path expects display-linear Rec.709/sRGB after source decoding. Value
1 represents paper white, and values above 1 carry highlights in an
extended-range FP16 projection image. Incoming PQ or scene-linear engine
values require their own conversion to this input convention. The
single-projection path avoids the current 8-bit multi-layer scratch images.
Those scratch images and application HDR negotiation remain separate work.

The shader scales colours by luminance, uses a shoulder above paper white
to fit the configured source peak into the measured panel peak, and moves
out-of-gamut bright colours towards equal RGB at constant working-space
luminance. It applies the inverse measured grey response after compression.
The grey fit assumes similar per-channel response and sRGB-compatible
chromaticities. It needs separate gamut measurements to establish colour
accuracy through the lens.

This experiment uses luminance available in the existing tagged SDR transport.
An increase over the chosen paper-white level can reproduce some of an HDR
source's contrast. Restoring the PS5's native HDR driving mode would require
separate evidence of negotiated HDR signalling and the corresponding panel
response.

## Software verification

On 29 November 2026, with working-tree changes based on `07a7d2589d`, the
native Metal shader produced the expected 10-bit codes offscreen for black,
half white, paper white, a rolled-off highlight and the selected model peak.
Red and blue stayed in their respective packed channels. Offscreen diagnostic
readback produced the expected codes for raw 0.5, calibrated paper white and
100-nit PQ.

An isolated service on the configured KosmicKrisp driver opened three
linear FP16 compositor images and completed a 100-frame simulated OpenXR
session with ordinary SDR source images. This exercises the renderer, Metal
handoff and presentation path with a synthetic profile. The new path still
needs a headset timing comparison, local photometry and an extended-range
OpenXR source check. The PQ probe has been verified to generate the requested
code values on the GPU. Headset interpretation of those codes is unmeasured.
