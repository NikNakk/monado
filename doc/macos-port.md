<!--
Copyright 2026, Collabora, Ltd.

SPDX-License-Identifier: BSL-1.0
-->

# macOS / PS VR2 Port Status

**2 January 2027 — upstream v26.0.0.** `integration/upstream-v26.0.0` merges
the upstream release onto the 30 December release commit `3e89760d3`. Offline
Sense replays and Threshold XR game replays match that release. See the
[upstream sync record](#upstream-sync). A headset run is pending and no
deployed runtime was changed.

**25 December 2026 — upstream sync.** `integration/upstream-20261225` merges
upstream `70160224c`, including the 17 December candidate below. Its service
and clients must be built together. See the [upstream sync record](#upstream-sync)
for decisions, deferred tracker commits and test results. Headset evaluation
is pending and no deployed runtime was changed.

**20 December 2026** — Experimental stereo ASW remains opt-in.
[Depth ASW coverage and yaw checks](macos-psvr2-timing-diagnostics.md#depth-asw-gaps-and-yaw--20-december-2026)
cover reported moving-object gaps and late frames. The patch awaits headset validation.
[Offscreen graphics checks and GPU timings](macos-psvr2-timing-diagnostics.md#asw-offscreen-checks--20-december-2026)
cover KosmicKrisp and MoltenVK. Headset cadence and Wine depth delivery
remain unverified.

**26 December 2026 — frame-stepped session replay.** Merged from the
17 December replay branch. The remote driver can read
frame-indexed PS VR2 sessions from the Threshold XR regression helper.
The private service also drives Open Brush and saves three stereo pairs.
A scene readiness signal supports Talos VR and Half-Life 2 VR under Wine.
See [session replay](macos-env-toggles.md#frame-stepped-session-replay).
It is off unless `REMOTE_REPLAY_FRAMES` is set.

**17 December 2026 — upstream integration candidate.** The local branch
`integration/upstream-20261217` merges upstream `f00d9558b` onto
`eeacc34e7` with the [compute scanout correction](macos-psvr2-timing-diagnostics.md#compute-scanout-row--17-december-2026).
Its service and clients must be built together. The IPC protocol now returns
an allocation collection ID on swapchain creation. Clients request native
images from that collection, using the existing XPC transport for IOSurfaces
and shared Metal textures. Private scratch and direct Metal imports expose
Vulkan images only. System contexts own teardown, including the optional
hosted compositor. The fork's Constellation tracker and Sense fusion remain
in place. The upstream optimiser changes and their quaternion test depend on
a different tracker and were left out.

Isolated arm64 builds (including the hosted compositor) and the x86_64
OpenXR client built successfully. All 109 macOS tests passed. The expanded
unified-handle test also passed with Homebrew MoltenVK and the refreshed
MacLauncher KosmicKrisp build. Linux CI, live service/client interoperability
and headset evaluation remain pending. No deployed runtime was changed.

**3 December 2026: the foveation image-map work is merged** from
`integration/foveation-image-maps`. It brings angular profiles through
threshold-foveation, rate maps and profiles published on Metal swapchain
images, the process profile and frame-end signal for foveating drivers,
[selectable Gaussian shapes](macos-openxr-foveation.md#selectable-angular-shapes-experimental-version-6),
[legacy angular intermediate maps](macos-openxr-foveation.md#legacy-angular-intermediate-maps-experimental-version-5),
[non-selecting lookups](macos-openxr-foveation.md#non-selecting-lookup-experimental-version-4)
and simulated gaze and rotation controls. Optional threshold-foveation
functions now come from the copy Monado links rather than the first one
loaded. All of it remains opt-in; installed runtimes are unchanged.

The active native install and on-demand service use `v25.1.0-2746-g4bdc82e50`
from `integration/foveation-image-maps`. The [26 November loader repair](macos-service-direct-xpc.md#foveation-runtime-loader-repair-2026-11-26)
restores extension enumeration and passes an offscreen Metal foveation session.

**22 November 2026: WSI is the default presenter.** Native remains the
explicit fallback for passthrough sessions (`XRT_MACOS_PRESENTER=native`)
until passthrough is fixed under WSI. See
[the selector](macos-wsi-migration.md#wsi-default-22-november-2026).

The [20 November native presentation feedback change](macos-psvr2-timing-diagnostics.md#native-presentation-feedback--20-november-2026)
decouples prediction calibration from tracing, adds ordered display-generation
feedback and observes a provisional baseline separately from extra refreshes.
The legacy EMA still drives prediction; split prediction and headset acceptance
remain pending. Presentation scheduling and the opt-in guard policy are retained.

The [17 November Sense confirmation investigation](macos-pssense-occlusion.md#recorded-prior-reproduction-and-confirmation-retry-17-november)
reproduces in-view controller losses using recorded live priors. A tentative-track
refine retry and a [filter-reset alignment refresh](macos-pssense-occlusion.md#lit-gap-diagnosis-stale-alignment-after-a-filter-reset-17-november)
improve offline recovery and pass focused tests; one startup tradeoff, Linux CI
and wearer acceptance remain. Service/native and Wine runtimes are now installed
at `v25.1.0-2701-gc777eeb73` for the user-operated check; preferences are preserved.

The [17 November Sense LED model replay](macos-pssense-led-model-comparison.md)
compares Sony, our measured correction and PSVR2Toolkit's new calibrated table
on eight recordings. Toolkit has worse common-timestamp median reprojection
error than our correction for both hands in every session, with similar solve
coverage. Retain the existing correction where selected; runtime defaults and
installed settings are unchanged.

The [31 October acquisition-phase candidate](macos-wsi-acquire-phase.md)
moved graphics WSI image acquisition from after submit to render entry. Desktop
sessions passed, but headset pilots showed more source reuse and one
unexplained game-side Metal abort, so it was not accepted and its code was
removed on 7 November. Runtime defaults are unchanged.

The [native ARM64 Alyx dual-Vulkan investigation](macos-alyx-kosmickrisp.md)
(19-20 October, from `codex/alyx-dual-vulkan`) records isolated KosmicKrisp and
MoltenVK selection, the [ARM64 static audit](macos-alyx-arm64-static-audit.md),
the [constrained host](macos-alyx-constrained-host.md), [strict Vulkan
tests](macos-alyx-strict-vulkan.md) and the [first native gameplay
runs](macos-alyx-first-headset-check.md) on the simulated HMD. Its finding that
KosmicKrisp lacks Metal-object interop was superseded by the later KosmicKrisp
work on `claude/kk-fdm-stage1`; of that line only the generic external FD sync
guard and its test are integrated here. The branch's own Vulkan negotiation
repair (`914b89368`) is not merged, since the main line's `4a873825d` and
`90a6cdb64` cover it. PS VR2 gameplay and FDM remain unverified.

The [WSI KK follow-up](macos-wsi-kk-followup.md) tests explicit WSI graphics and
compute paths and removes a service-only dependency on GOOGLE display timing.
Hosted/adaptive feedback gates and native runtime defaults remain unchanged.

The isolated [KK compositor follow-up](macos-kk-compositor-followup.md) adds an
opt-in private-scratch path and records timestamp and host-event compatibility
gates. Desktop Alyx reaches the single-projection fast path; headset acceptance
and an installed compositor driver change remain outstanding (24 October 2026).

WSI became the default presenter on 22 November 2026: an unset or invalid
`XRT_MACOS_PRESENTER` now selects calibrated CV WSI. `native` remains the
explicit fallback for PS VR2 passthrough. WSI offers an
[opt-in graphics passthrough path](macos-wsi-vulkan-passthrough.md#graphics-passthrough-candidate)
with `XRT_MACOS_WSI_PASSTHROUGH=1`. Its headset motion and cadence still need
validation. The presenter and passthrough opts are read once per process, so
switching requires a service restart.

Presenter selection now uses `XRT_MACOS_PRESENTER=wsi|wsi-adaptive|native`
(default `native`). `wsi` selects calibrated CV WSI; the old WSI selection
booleans are retired. See [selector migration](macos-wsi-migration.md#unified-presenter-selector-17-october-2026).

The [WSI passthrough parity change](macos-wsi-migration.md#calibrated-wsi-passthrough-prepared-16-october-2026)
now reuses native camera calibration and rotational correction on the WSI
integration worktree. Camera-only and gentle blended-motion
checks pass, but rapid-motion shimmer is worse than the native control. Earlier
wake-up improves measured WSI cadence without consistently fixing the image;
the [Vulkan camera replacement](macos-wsi-vulkan-passthrough.md) now removes
those blocking waits and reaches about 117–119 presents/s in short functional
runs, with final camera CPU submission around 0.38–0.42 ms median.
The subsequent moving-head check still shimmers despite 118.18 presents/s;
WSI default promotion remains blocked on visual quality. The user independently
isolates `XRT_COMPOSITOR_COMPUTE=1` as the trigger in WSI testing and reports
native is fine. Native uses compute by default; focus on WSI compute/output.
Visual acceptance remains pending; native is still default (16 October 2026).
A [private-output candidate](macos-wsi-vulkan-passthrough.md#private-compute-output-candidate)
keeps WSI compute/camera shader writes out of presentation images. Since
18 October a [fragment output pass](macos-wsi-vulkan-passthrough.md#fragment-output-pass-18-october-2026)
replaces its copies and the camera compute pass, leaving presentation images
as render targets only. Its visual quality, direct scanout and performance
are untested on hardware.
`SIMULATED_DESKTOP=1` runs a [simulated HMD in a desktop window](macos-desktop-simulation.md)
on the built-in display, steered with the trackpad, for headset-free checks of
the WSI compute path (not passthrough).

The opt-in generic Vulkan WSI target and its experiment are committed on
`claude/macos-wsi-integration` (worktree `build/review/wsi-integration`), with
display refresh requests now applied between frames by the main compositor for
every target and pacers changing period in place. Native stays the default.
The functional headset checks pass on the branch itself (refresh cycles for
native and all WSI modes, hosted WSI, passthrough pixel checks and native
shutdown; see [the branch validation](macos-wsi-migration.md#headset-validation-of-the-branch-16-october-2026)).
Visual acceptance,
calibration/rotation parity for WSI passthrough and automatic recovery remain
pending. See [the integration notes](macos-wsi-migration.md#integrated-branch-15-october-2026). An opt-in correction lets the stock adaptive pacer keep display-rate
cadence on WSI with about one refresh less latency at 90 Hz, at the cost of
worse tails; see [the adaptive pacing results](macos-wsi-generic-experiment.md#corrected-feedback-for-the-adaptive-pacer-16-october-2026).

The [graphics integration review](macos-graphics-integration-review.md) is now
integrated locally into `macos-upstream-clean` by the user-approved fast-forward
to `c2c608a3f`. Both native Vulkan sharing options default to on, with independent
`=0` fallbacks. Lifecycle/clock review fixes and the separately approved
[Linux solver correction](macos-linux-solver-gate.md) are included. Linux passes
48/48 tests and macOS 78/78. The [installed service and Wine x64 client](macos-service-direct-xpc.md#integration-service-and-matching-wine-client-installation--2026-10-14)
now match `v25.1.0-2310-g84b3749c2`, with the existing LaunchAgent preferences
preserved. The remote branch has not been pushed. The earlier user headset
checkpoint covers the original Vulkan implementation; visual testing of the
new installed build is a [required publication gate](macos-graphics-integration-review.md#installed-build-headset-gate-before-publication).
The original hardware approval predates the barrier-fence and teardown fixes.
The isolated [Vulkan acquire loss-status fix](macos-vulkan-acquire-loss-status.md)
removes acquire-side event dispatch and is now integrated locally. Matching
service/native and Wine x64 runtimes are installed at `v25.1.0-2314-gcd9294f8c`
for the requested headset checks; visual acceptance is pending.

The [2026-10-14 Vulkan Metal swapchain follow-up](macos-vulkan-metal-swapchains.md)
keeps MoltenVK, adds opt-in native Vulkan array/depth images through standard
Metal object import, and preserves the existing shared-event frame handoff.
Exact GPU-ordered pixels pass within and across processes; service `hello_xr`,
recovery and repeated-session tests pass. The user confirms service/hosted arrays and `hello_xr` with readbacks disabled.
An initially black hosted-array probe was fixed by polling visibility events;
the runtime sharing path was unchanged. KosmicKrisp research is archived; no integration merge or
installed runtime change is included.


The [2026-10-13 GPU-efficiency study](macos-compositor-gpu-efficiency.md) retains
opt-in quad bounds, a guarded projection-plus-quads specialization, GPU pass
profiling and repeatable benchmarks. Rejected presentation, buffering, fusion
and map-packing experiments are removed. Defaults remain unchanged; game-layer
applicability and visual acceptance are separate gates. The measurements predate
the subsequent Metal GPU priority work and do not establish their combined gain.
The [projection workload census](macos-projection-workload-census.md) now shows
UE blocked by an identity color-scale/bias flag, while native Unity, Wine
Hyperbolica and sampled SteamVR Home already use the single-projection fast path.
Current captures preserve installed GPU priority 0. The subsequent
[cross-platform identity-transform fix](macos-projection-identity-color-transform.md)
restores UE fast-path eligibility and cuts measured compositor GPU time from
2.645 to 1.255 ms; non-identity transforms and other gates are preserved.

The [SteamVR ownership/OpenVR follow-up](macos-steamvr-keyed-ownership-followup.md)
now measures substantial pose-wait overlap during Home's keyed ownership.
The subsequent [vsync trial](macos-steamvr-vsync-trial.md) keeps notifications
alive through source stalls but does not resolve loaded Home acquire delays;
the unsuccessful clock experiment is removed.
Re-analysis finds SteamVR starting at 90 Hz and Home holding the token in
WaitGetPoses until its next frame; a refresh-rate and handoff trial is built.
Root cause of Home's three-refresh cadence: DXMT D3D11 textures answered
D3D10 interfaces, so SteamVR treated Home as D3D10 and never measured its GPU
time; Home's auto-fidelity then ran at maximum resolution. DXMT `8624164`
fixes the classification; Home settles at about 114 frames/s.

> **Visual regression resolved:** the user confirms the explicit macOS
> output-image barrier removes black noise with diagnostic readbacks off.
> Client-hosted GPU-reuse protection remains active. Keep both protections;
> rapid-rotation edge borders are a separate reported phenomenon. See the
> [recurrence record](macos-psvr2-timing-diagnostics.md#black-corruption-recurrence-after-cleanup--2026-10-03).


The [2026-10-03 inherited compositor audit](macos-inherited-compositor-audit.md)
summarises the validated pose/reuse fixes and the implemented pixel-readback,
non-macOS pose-selection and compatibility cleanup. This follow-up restores
upstream pose selection on every platform and removes default debug readbacks;
The output-barrier correction is headset-confirmed; Linux CI and residual-stall
work remain separate.

> **2026-10-03 target-pose correction:** the macOS compute renderer now retains
> freshly predicted scanout poses rather than overwriting them with recently
> submitted application poses. A low-cost UE preflight verifies all 609 compared
> renderer/query orientations match. The subsequent moving-head UE pair confirms
> regular judder is gone, while separate presentation stalls persist. Build,
> all 36 macOS CTests and 15 Python diagnostics pass. See the
> [fix and next workload pair](macos-psvr2-timing-diagnostics.md#fresh-scanout-target-fix--2026-10-03).

> **Local Metal reuse correction:** shared-event readiness and presentation
> waits are active, but the local swapchain path lacked GPU-read completion
> protection before returning source images to the app. It now enables the same
> timeline guard as service-owned Metal swapchains. Actual reuse-wait checks
> pass; the user now confirms this fixes the partial black frames/black noise.
> Regular judder and source-image corruption are resolved in the tested UE path;
> occasional stalls remain unresolved.
> See the [handoff evidence](macos-psvr2-timing-diagnostics.md#moving-head-confirmation-and-local-metal-image-reuse--2026-10-03).

> **2026-10-02 Wine hardware gate:** the experimental in-process runtime passed
> PS VR2 runtime-owned 2D/array image pixel checks and Opaque hello_xr. Hosted
> compositing initializes inside Wine, but currently runs at 60 Hz on the 120 Hz
> display. Visual confirmation and full-rate validation remain pending. See
> [the hardware evidence](macos-wine-in-process-endpoint.md#ps-vr2-hardware-gate-2026-10-02).

This document is the high-level status and roadmap for the experimental Monado
port to Apple Silicon macOS, with PS VR2 as the primary headset.

**Status date:** 2026-10-12

**Native GPU startup hang resolved:** the renderer now waits for the previous
frame before reusing command/descriptor pools and uniforms. The subsequent
native three/four-image hardware checks pass. An opt-in presentation latency
guard demonstrates one-refresh recovery, but latency can rebound, so it remains
off by default. See the [hardware evidence](macos-gpu-sync-hardware-tests.md).

The macOS tracing facade now also supports opt-in Instruments signposts,
independently of Perfetto and CSV capture. Synthetic Instruments metadata parity
and offscreen runtime tracing pass; physical Instruments profiling remains
outstanding. See the [tracing workflow](macos-gpu-sync-perfetto.md#native-instruments-signposts-2026-10-12).

**Current integration branch:** `macos-upstream-clean`

**2026-10-25 Sense occlusion follow-up:** native Alyx logs show both right HID
transport failures and separate optical losses. Live loss diagnostics and an
opt-in application-only inertial position horizon are prepared; hardware
validation remains pending. See [evidence and capture settings](macos-pssense-occlusion.md).

**PS Sense 6DoF integration, updated 2026-10-08:** the joint multi-camera
solver, EKF, LED bootstrap and calibration/session tools are integrated.
OpenBrush 3D painting is confirmed. The user has also exercised the combined
quick-lock, headset-detector and reconnect defaults in games for 10–20 minutes.
The revised LED profile and oriented reacquisition improved tracking and
avoided lockouts in the recorded successful sessions. Keep 6DoF opt-in while
broader reliability and Linux CI validation continue. See the
[integration and application evidence](macos-pssense-6dof-integration.md).

Display-pacing benefits from optimisation remain to be measured independently.

The integration includes the
[failed CADisplayLink-owned compositor experiment record](macos-cadisplaylink-owned-compositor-experiment.md)
as required documentation. Its rejected execution modes remain removed;
ordinary CA pacing and client-hosted compositing remain the chosen architecture.
The record and detailed evidence accompany this integration.

The user confirmed this integration target on 2026-10-03, superseding the older
Wine-named and Game Mode sync targets. It contains the native macOS, PS VR2, compositor,
depth, passthrough, foveation, service/XPC, Chromium-sharing and Wine/OpenVR
work, plus the `standards/*` branches for `XR_KHR_generic_controller` and
`XR_FB_foveation` / `XR_META_foveation_eye_tracked`. PS Sense optical 6DoF
development continues separately, with an experimental opt-in runtime port
now available here for hardware validation.

Client-side compositing originated on `claude/game-mode-priority-issue-xkx6m7`
and is present on the current integration branch. Multi-client handoff and
teardown still need hardware validation.

This is development work, not an upstream-supported or packaged Monado target.

## Current state at a glance

| Area | Status | Notes |
| --- | --- | --- |
| Native Monado service/runtime on Apple Silicon | **Working** | `monado-service`, OpenXR runtime, Unix IPC and macOS launchd/XPC integration all run natively. |
| PS VR2 HMD discovery and 6DoF head tracking | **Working** | Uses the headset's own SLAM/IMU path. |
| PS VR2 display/compositor output | **Working** | Vulkan distortion compositor presenting through Vulkan WSI by default (since 22 November 2026); the native Metal/CAMetalLayer presenter is the passthrough fallback. |
| Game Mode (fullscreen games) | **Working, opt-in** | macOS throttles `monado-service` under Game Mode. With `XRT_MACOS_CLIENT_COMPOSITOR=1` the client composites in its own process and the service hosts its layer; hardware-validated with Unreal at 120 Hz under Game Mode. Handoff between clients is implemented but not yet run on hardware. |
| Native OpenXR Metal clients | **Working** | Used by native samples and the engine/browser ports below. |
| Unity | **Working proof** | Open Brush is the main Unity validation application. |
| Unreal Engine | **Working proof** | Native Metal/OpenXR path exists in the UE fork. |
| Godot | **Working proof** | Native macOS OpenXR path exists in the Godot fork. |
| Chromium WebXR | **Working, still being hardened** | Immersive WebXR works; the sandboxed SharedImage/IOSurface/shared-event path is still active work. |
| Swift OpenXR wrapper | **Working** | SwiftXR provides the native Swift-facing layer used by shell experiments. |
| Swift VR home/shell | **Working experimental shell** | SwiftXRShell provides launcher/home, immersive video, desktop/panel support and system-overlay experiments. |
| PS Sense 3DoF, buttons and haptics | **Working experimental** | Native IOKit HID discovery/input is present on the integration branch. Sense also maps to `XR_KHR_generic_controller` (opt-in, `XRT_FEATURE_OPENXR_INTERACTION_KHR_GENERIC`). |
| PS Sense optical 6DoF | **Integrated, experimental opt-in** | Joint tracker + EKF; user-confirmed 3D painting in OpenBrush. Revised defaults validated in 10–20 minute game sessions; broader reliability checks remain. See the [launch procedure](macos-pssense-6dof-integration.md#build-and-run-the-opt-in-openxr-trial). |
| Depth layers | **Off by default** | `XR_KHR_composition_layer_depth` is not exposed on macOS unless configured with `-DXRT_FEATURE_OPENXR_LAYER_DEPTH=ON`; depth-aware reprojection additionally needs `XRT_COMPOSITOR_DEPTH_REPROJECTION=1`. Depth swapchain formats (including `Depth32Float_Stencil8`) are still creatable. |
| Wine OpenXR / OpenVR | **External compatibility project** | Wine/OpenVR integration has moved to [NikNakk/macos-wine-xr](https://github.com/NikNakk/macos-wine-xr); Monado retains only generic macOS/Metal runtime and resource-handoff support. |
| SteamVR games under Wine | **External experimental path** | Game compatibility and launch policy are tracked in [NikNakk/macos-wine-xr](https://github.com/NikNakk/macos-wine-xr) and the relevant OpenVR compatibility projects. |
| PS VR2 passthrough in Monado | **Working experimental path** | Stock-headset BC4 cameras are wired to `XR_FB_passthrough` on macOS using a GAV-derived initial fisheye projection; the opt-in transferred calibration is visually confirmed in camera-only and blended-scene service compositing. Blended hosted compositing is also visually confirmed. Rotation correction has user-confirmed hosted alignment during yaw, pitch and roll and now defaults on with valid calibration. Both compositor modes automatically load a serial-bound user calibration. The user confirmed the defaults check and acceptable subjective latency on 2026-10-09; formal latency measurements remain follow-up. |
| PS VR2 eye tracking | **Working experimental** | `XR_EXT_eye_gaze_interaction` using the Sony calibration blob plus an optional 9-point user calibration; gaze activates lazily. Accuracy still needs broader hardware validation. |
| Foveated rendering | **Hardware-validated, opt-in at build time** | Fixed `XR_FB_foveation` / `XR_FB_foveation_configuration` works without gaze; `XR_META_foveation_eye_tracked` adds runtime-owned gaze. Validated on PS VR2 through `monado-service`. Metal is the only rendering backend, via the experimental `XR_MNDX_foveation_metal` companion. |
| SteamVR Home | **Working experimental Wine path** | Home and Settings/other menus are user-confirmed through the external SteamVR driver and OpenXR. Occasional checkerboards, variable pacing and a non-fatal startup dialog remain unresolved; see the [October 9 follow-up](macos-psvr2-timing-diagnostics.md#wine-application-follow-up--2026-10-09). |
| End-user packaging | **Not done** | Development launchd installation exists, but there is no polished signed/notarized installer or settings application. |

## Native macOS architecture

The port keeps Monado's normal split between OpenXR clients and
`monado-service`.

```text
native OpenXR app / engine / browser XR process
                    |
                    | OpenXR + Monado IPC
                    v
             monado-service
                    |
                    | Vulkan compute/distortion compositor
                    | via MoltenVK
                    v
        IOSurface / Metal presentation bridge
                    |
                    v
           CAMetalLayer / PS VR2
```

The PS VR2 is discovered over USB through libusb. The HMD's own SLAM plus IMU
provides native head tracking. The display target finds the PS VR2 macOS display,
keeps Monado's Vulkan compositor, exports the completed compositor images through
Apple-compatible Metal/IOSurface mechanisms, and performs final presentation
through a native `CAMetalLayer`.

CADisplayLink drives compositor pacing by default, using actual refresh
timestamps and the measured period. Corrected 2026-10-03 headset captures
closely match CV; the heavy Unreal/Game Mode pair favours CA in completion
cadence. `XRT_MACOS_DISPLAY_LINK=cv` retains the legacy fallback, also selected
automatically if CA is unavailable. Fully buffered hosted UE repeats physically favour CA under heavy load
(105.18 vs 100.08 Hz); 90 Hz and subjective coverage remain pending. See [the default decision](macos-psvr2-timing-diagnostics.md#cadisplaylink-promoted-to-default--2026-10-03).
Presentation is
asynchronous: a newest-frame worker acquires drawables off the compositor
thread and presents with a minimum duration of 8 ms, and the compositor thread
runs under a Mach time constraint. GPU hand-off uses Metal shared events. The
CAMetalDisplayLink driven and hybrid modes, stale-frame substitution and most
other pacing experiments tested worse and have been removed; see
[the toggle inventory](macos-env-toggles.md). Frame pacing and reprojection
are still active engineering areas rather than finished product behaviour.

See:

- [PS VR2 timing diagnostics](macos-psvr2-timing-diagnostics.md) (current
  defaults at the top)
- [judder evidence and analysis](macos-psvr2-judder-evidence.md)
- [latest-frame worker](macos-psvr2-latest-frame-worker.md) and
  [stale-frame substitution](macos-psvr2-stale-substitution.md) (history)

### Game Mode and client-side compositing

When a fullscreen game has Game Mode, macOS backgrounds `monado-service` from
outside the process: every service thread drops to priority 4 on the E-cores,
and the headset compositor falls to 13–18 fps. XPC importance and launchd
`ProcessType` cannot undo this; an importance lease was tried and removed.

The fix moves the compositor into the game's process. With
`XRT_MACOS_CLIENT_COMPOSITOR=1` in the application's environment, the IPC
client creates Monado's main compositor in-process, presents into a
`CAMetalLayer` inside a `CAContext`, and the service shows that context on the
headset window through a `CALayerHost`. Tracking stays in the service: phase 1
measurements showed PS VR2 USB delivery is essentially unaffected by Game Mode.
The distortion mesh, a distortion grid and passthrough camera frames are
copied from the service once or through shared memory, so no per-frame IPC
round trip is needed except pose queries.

```text
game process (Game Mode favours it)          monado-service (throttled)
-----------------------------------          --------------------------
OpenXR state tracker                          PS VR2 driver: USB, SLAM, IMU
main compositor (distortion/timewarp) <-poses- IPC head device
CAMetalLayer in a CAContext  --------------->  CALayerHost on the headset window
```

With Unreal under Game Mode, the in-process compositor held 120 Hz (interval
p50/p99 8.34/8.6 ms) against 62/107 ms through the service. See
[the client compositor design](macos-client-compositor-design.md) for the
phases, handoff protocol and test procedure, and
[remote layer hosting](macos-remote-layer-hosting.md) for the probe
measurements behind it.

## macOS graphics and process sharing

Several sharing paths coexist because clients have different process and
graphics constraints.

### Normal native Monado clients

The native macOS graphics-buffer abstraction uses Apple objects rather than
pretending Unix file descriptors are portable graphics handles. IOSurface-backed
swapchains can cross the ordinary Monado service/client boundary, and Metal
objects can be imported into the MoltenVK compositor through
`VK_EXT_metal_objects`.

Depth textures are a special case: Metal depth/stencil textures are not
IOSurface-backed, so the depth-swapchain path exports/imports the underlying
Metal texture object directly.

The integration branch now also prefers IOSurface-backed service-created Metal
swapchains when the requested descriptor permits it. That is particularly
important for clients such as Chromium which can then use standard IOSurface
sharing mechanisms.

### XPC Metal side channel

The normal Monado protocol remains on the Unix socket. XPC is a narrow macOS
side channel used for:

- launchd activation of `monado-service`;
- IOSurface transfer for native clients' swapchains. The client creates the
  surfaces and publishes them to the service under a token only its own PID
  can redeem, so they travel as Mach ports and are not global. (Surfaces sent
  by ID must be `kIOSurfaceIsGlobal`, which lets any process open them; new
  native clients should prefer the PID-scoped XPC/Mach-port path.);
- `MTLSharedTextureHandle` transfer where IOSurface is not the right carrier;
- `MTLSharedEventHandle` synchronization;
- process ownership/lifetime of shared Metal resources.

The service can be installed as an on-demand per-user LaunchAgent. See
[macOS direct service XPC activation](macos-service-direct-xpc.md).
The [2026-10-09 local installation](macos-service-direct-xpc.md#current-local-installation-2026-10-09)
selects the current native build through the system OpenXR runtime link and
preserves the user's Sense 6DoF, reconnect and client-compositor preferences.

### Chromium

Chromium adds another process boundary: the XR process owns the OpenXR session
while the GPU process owns the SharedImage/ANGLE rendering resources.

The Monado branch therefore exposes a small standalone helper,
`libmonado_metal_xpc_client.dylib`, supporting one-time claimable Metal texture
tokens and recreation on the receiving process's exact `MTLDevice`.

The preferred longer-term Chromium path is standard IOSurface sharing wherever
possible, with shared-event fence propagation for GPU synchronization. The
claimable-token helper remains available for cases that genuinely need an
explicit Metal handoff.

## OpenXR and compositor features

The macOS port now supports substantially more than the original bring-up:

- native OpenXR sessions through the normal loader/runtime path;
- native Metal graphics binding;
- service-backed swapchains;
- projection layers;
- cube composition layers used by newer WebXR Layers work;
- `XR_KHR_composition_layer_depth` for native Metal clients (opt-in at
  configure time; off by default on macOS);
- `XR_FB_passthrough` layers rendered by the final Metal presentation pass;
- `XR_EXT_eye_gaze_interaction` on PS VR2;
- opt-in `XR_FB_foveation`, `XR_FB_foveation_configuration`,
  `XR_META_foveation_eye_tracked` and experimental `XR_MNDX_foveation_metal`;
- opt-in `XR_KHR_generic_controller`, mapped for PS Sense and for Touch-family
  and Index devices, and preferred over `simple_controller` as a fallback;
- experimental depth-aware positional reprojection in the compute compositor;
- multi-process Metal/IOSurface resource sharing;
- application GPU-completion waits before compositor reuse;
- launchd/XPC service activation and per-client Metal-resource ownership;
- opt-in in-process compositing for clients, hosted by the service's headset
  window (Game Mode). Hosted bindings now have explicit ownership, with
  read-only passthrough descriptors and synchronous teardown hiding; the
  refactor and handoff still await macOS/on-headset validation (see
  [the design note](macos-client-compositor-design.md#ownership-and-teardown-hardening-2026-10-01)).

The native diagnostic target remains useful for runtime regression testing:

```sh
XR_RUNTIME_JSON="$PWD/build/arm64/openxr_monado-dev.json" \
  ./build/arm64/src/xrt/targets/psvr2_openxr_test/psvr2-openxr-test
```

Depth submission can be exercised with:

```sh
XR_RUNTIME_JSON="$PWD/build/arm64/openxr_monado-dev.json" \
  ./build/arm64/src/xrt/targets/psvr2_openxr_test/psvr2-openxr-test --depth-layer
```

Environment blending can be compared with `--blendmode Opaque` (the default)
and `--blendmode AlphaBlend`. The app logs the runtime's advertised primary-stereo
blend modes and rejects an unsupported selection before creating a session.
AlphaBlend clears the projection background transparent and enables source-alpha
composition. It does not require `XR_FB_passthrough`; that extension is tested
separately by `--passthrough`. `XR_RUNTIME_JSON` can select Meta XR Simulator for
a native Metal reproduction without Wine/DXMT or a connected PS VR2. This mode
has not yet been validated on hardware.

On 2026-10-02, the user confirmed that the native test app ran against Meta XR
Simulator with `--blendmode AlphaBlend`, without `--passthrough`, and did not
crash. The tested source was `7fd7f2835693d447d46da933e9a54c9f71ddfae9` plus the
local blend-mode selection changes. Run duration and Metal validation settings
were not recorded. This does not reproduce the Wine `hello_xr` assertion through
the generic bridge; compare swapchain configuration and frame/layer submission
before attributing that failure to general runtime alpha-blend support.

Controlled repeats later that day isolated Metal validation: native Opaque
survived 6 seconds with `MTL_DEBUG_LAYER=1` and exited cleanly on SIGINT; native
AlphaBlend aborted with the same IOSurface shared/managed-storage assertion.
With `MTL_DEBUG_LAYER` unset, native AlphaBlend survived 8 seconds and exited
cleanly on SIGINT. Both runs used Meta XR Simulator 207.0.0 on Apple M5, the
same source above, and no PS VR2 hardware. This gives a native reproduction of
the assertion independent of Wine/DXMT. The bridge comparison also corrected an
invalid shared-event device check; bridged hello_xr then completed 348 alpha
frames without validation. See the
[external evidence ledger](https://github.com/NikNakk/macos-wine-xr/blob/main/docs/native-openxr-backend.md)
for swapchain/layer differences and the local follow-up results. The correction
and evidence updates are local pending publication.

The same target also has `--passthrough` / `--passthrough-only`,
`--generic-controller` (cyan left/orange right grip cubes and aim rays; grey
when valid but untracked, hidden when invalid), `--gaze` / `--gaze-calibrate`, and `--fb-foveation` /
`--fb-eye-foveation` modes for the corresponding extensions. The generic
controller and foveation modes need their opt-in CMake features.

The remaining OpenXR work is now mostly breadth, conformance and polish rather
than "can a native application render to the headset at all?"

## Application and engine ecosystem

The macOS Monado work spans several repositories. These links are part of the
port documentation deliberately: changes often have to be coordinated across
the runtime and a client/engine.

### Unity / Open Brush

- Repository: [NikNakk/open-brush](https://github.com/NikNakk/open-brush)
- macOS OpenXR branch:
  [`macos-openxr`](https://github.com/NikNakk/open-brush/tree/macos-openxr)

This is the main Unity proof-of-concept. The branch contains the macOS OpenXR
loader/startup work and macOS-specific mirror/performance adjustments needed to
run a real Unity XR application against Monado.

### Godot

- Repository: [NikNakk/godot](https://github.com/NikNakk/godot)
- active macOS XR branch:
  [`macos-xr-decoupled-present`](https://github.com/NikNakk/godot/tree/macos-xr-decoupled-present)

This is the Godot native OpenXR/macOS validation path, including work to avoid
letting the ordinary macOS window-present path dictate XR compositor cadence.

### Unreal Engine

- Repository: [NikNakk/UnrealEngine](https://github.com/NikNakk/UnrealEngine)
- active branch:
  [`macos-openxr-metal`](https://github.com/NikNakk/UnrealEngine/tree/macos-openxr-metal)

This contains the UE native Metal/OpenXR bridge, explicit OpenXR swapchain
lifecycle work and render-completion synchronization used for the macOS VR
validation build.

### Chromium / WebXR

- Repository: [NikNakk/chromium](https://github.com/NikNakk/chromium)
- active branch:
  [`macos-openxr-webxr`](https://github.com/NikNakk/chromium/tree/macos-openxr-webxr)

Chromium detects and uses the native macOS OpenXR runtime and can enter immersive
WebXR sessions. Current work is the production-quality SharedImage path:
IOSurface-backed resources, correct descriptor/layer sizes, sandbox-safe sharing
and Metal shared-event fences.

### SwiftXR

- Repository: [NikNakk/SwiftXR](https://github.com/NikNakk/SwiftXR)

SwiftXR is the Swift-facing OpenXR wrapper/support library and contains native
macOS UI/panel and desktop-interaction support used by the shell.

### SwiftXRShell

- Repository: [NikNakk/SwiftXRShell](https://github.com/NikNakk/SwiftXRShell)

SwiftXRShell is the experimental macOS VR home/launcher. Current work includes
immersive video, desktop/panel interaction, application launch/lifecycle and a
controller-accessible system overlay. It should remain a client of standard
OpenXR where possible; Monado-specific behaviour is reserved for functionality
that genuinely requires runtime integration.

### External Wine / OpenVR compatibility

The external bridge now has a runtime-neutral native Khronos-loader host and
thin Win64 OpenXR thunk. Its simulated-HMD test on `macos-upstream-clean`
wrapped normal runtime-owned Metal images directly in DXMT (zero bridge
copies). This adds no Windows transport/state tracker to Monado. See the
external project's `docs/native-openxr-backend.md` for evidence and limits;
physical PS VR2 pacing and game regression testing remain pending.

- Wine/XR bridge and compatibility tooling:
  [NikNakk/macos-wine-xr](https://github.com/NikNakk/macos-wine-xr)
- OpenVR compatibility fork:
  [NikNakk/xrizer](https://github.com/NikNakk/xrizer)
- Earlier streaming/interoperability experiments:
  [NikNakk/BasaltVR](https://github.com/NikNakk/BasaltVR)

Wine-specific D3D clients, launch/provisioning scripts, transport policy and
game compatibility shims no longer live in the Monado tree. The external bridge
consumes Monado's generic macOS/Metal handoff mechanisms instead.

### Native PS VR2 reference player

- Repository:
  [NikNakk/gav-psvr2-player-mac](https://github.com/NikNakk/gav-psvr2-player-mac)

This is not the Monado runtime, but it is a useful independent reference for
native PS VR2 behaviour on macOS. In particular it has demonstrated native
headset display/tracking, immersive video and raw front-camera passthrough.

### PS VR2 reverse-engineering reference

- Repository:
  [NikNakk/PSVR2Toolkit](https://github.com/NikNakk/PSVR2Toolkit)

This is a reference source for Sony/PS VR2 protocol work rather than the active
macOS runtime branch.

### Meta XR Simulator

Meta XR Simulator is an external compatibility target rather than a Monado fork.
It is useful for checking whether engine/client-side work remains portable across
OpenXR runtimes. Only the subset actually tested there should be described as
validated; Monado-specific PS VR2, XPC and Wine paths naturally do not apply.

## PS Sense controllers

### What is already on the integration branch

The current integration branch contains the native macOS IOKit HID path and the
basic PS Sense runtime integration needed for:

- controller discovery;
- orientation/3DoF tracking;
- buttons/analogue inputs;
- haptics;
- OpenXR interaction-profile experiments, including an opt-in
  `XR_KHR_generic_controller` mapping (L1/R1 drives squeeze/value, and
  grip_surface prefers a calibrated palm pose);
- HMD-relative synthetic position/arm-model experiments used while optical
  position is unavailable.

These are useful for application bring-up and have also enabled initial
Wine/OpenVR interaction testing.

### Optical 6DoF branch

Tracking development and diagnostic evidence originated on a separate branch;
the current joint + EKF path is now ported here behind `PSVR2_SENSE_6DOF=1`.
Use the [current integration procedure](macos-pssense-6dof-integration.md) for
runtime testing. Historical branch references:

- branch:
  [`macos-pssense-6dof`](https://github.com/NikNakk/monado/tree/macos-pssense-6dof)
- optical tracking notes:
  [`doc/pssense-optical-tracking.md`](https://github.com/NikNakk/monado/blob/macos-pssense-6dof/doc/pssense-optical-tracking.md)
- camera calibration notes:
  [`doc/psvr2-camera-calibration.md`](https://github.com/NikNakk/monado/blob/macos-pssense-6dof/doc/psvr2-camera-calibration.md)

That branch has four-camera calibration, LED timing/bootstrap work, recorded
session tooling and multi-camera constellation solving. Static illumination and
pose experiments have reached strong results, but sustained dynamic tracking,
reacquisition, filtering and absolute controller-to-HMD consistency still need
to be made reliable. It should not be described as production 6DoF yet.

The intended merge gate is not merely "a pose can be solved"; recorded and live
sessions should show stable dynamic tracking, bounded latency/jitter, robust
loss/reacquisition and both-controller operation without special manual setup.

## PS VR2 camera / passthrough

The headset's camera transport is no longer completely unknown. Camera streams
are already used by the Sense tracking work, and the earlier calibration branch
is retained for that history:

- [`macos-psvr2-camera-calibration`](https://github.com/NikNakk/monado/tree/macos-psvr2-camera-calibration)

The independent native player also demonstrates that the front-camera image can
be acquired and displayed on macOS.

The integration branch now has an experimental runtime path from the stock-headset BC4 camera stream through `XR_FB_passthrough` to the final macOS Metal presentation stage. See [PS VR2 passthrough on macOS](macos-psvr2-passthrough.md).

That path already covers the OpenXR API (`XR_FB_passthrough` create/start/
layer/resume), carrying passthrough layer state through IPC and the multi
compositor, and compositing the camera image behind application content in the
final Metal presentation pass. The opt-in transferred fisheye calibration is
visually confirmed in camera-only and blended-scene service compositing (2026-10-08); the tunable
approximation remains the default fallback. Perceived camera lag remains.

What is still missing before this should be considered calibrated MR support:

- a stable camera/calibration API in the PS VR2 driver, using real camera
  intrinsics/extrinsics instead of the fisheye/convergence approximation;
- rectification plus hardware timestamps and head-pose alignment for camera
  frames, and camera reprojection/late correction;
- passthrough style/colour-map controls, projected passthrough and
  depth-aware MR occlusion;
- robust stream restart when camera delivery stalls;
- permission and shell UX (for example the HMD function-button toggle).

## Eye tracking and foveation

A [2026-11-11 all-1.0 rate-map control](macos-psvr2-gaze-foveation.md#all-10-rate-map-control-2026-11-11)
adds a cached identity-map mode to the diagnostic and a simulated-HMD off/on/on/off
GPU comparison, isolating map binding from reconstruction. One/four-pass tests
on Apple M5 find no consistent GPU penalty above run-to-run variation. It changes
no runtime defaults or installed service settings.

The [2026-10-25 application-owned gaze investigation](macos-app-owned-foveation-investigation.md)
finds standard gaze-to-game input already available through EXT eye gaze.
Engine-owned Metal foveation is feasible with application reconstruction;
performance and Wine forwarding remain unvalidated. Existing FB/META defaults
and build gates are unchanged.
Its native Alyx follow-up identifies an existing FDM renderer and a concrete
OpenVR-centre / Vulkan-offset migration from the private xrizer-to-KK handoff;
this is separate from Monado's compact Metal swapchain path.

The macOS PS VR2 driver now has a usable eye-gaze path and an experimental
standards-facing foveation stack. The two are independent: foveation does not
need eye tracking, and eye tracking does not depend on foveation.

Public gaze input is exposed through `XR_EXT_eye_gaze_interaction`, using the
Sony calibration blob plus an optional 9-point user calibration.

Foveation uses the registered `XR_FB_foveation` and
`XR_FB_foveation_configuration` semantics, with `XR_META_foveation_eye_tracked`
as an optional extra:

- **Fixed foveation** (`XR_FB_foveation` levels, dynamic flag and vertical
  offset) is resolved into per-view centres from the session's view FOVs and
  works with no gaze at all.
- **Eye-tracked foveation** (`XR_META_foveation_eye_tracked`) is runtime-owned:
  Monado locates a private gaze space and projects it into per-view centres.
  The application never receives the gaze ray.

The coarse FB levels map onto graphics-API-independent `u_foveation` profiles,
and the resolved policy is carried through `xrt_foveation_state`.
Metal is the first rendering backend. Because OpenXR currently has no registered
Metal foveation companion equivalent to `XR_FB_foveation_vulkan`, the branch
uses the experimental `XR_MNDX_foveation_metal` extension only to expose the
runtime-selected `MTLRasterizationRateMap` and physical render size to a Metal
client.

The compositor receives the exact matching dense logical-to-physical map from
the swapchain cache and reuses the existing distortion/timewarp remapper, so no
separate full-resolution reconstruction pass is required.

PS VR2 gaze capability is provisioned by default but activated lazily through
feature reference counting. Eye-tracked foveation does not implicitly grant an
application `XR_EXT_eye_gaze_interaction` access.

See:

- [OpenXR foveation architecture on macOS](macos-openxr-foveation.md)
- [PS VR2 eye gaze](macos-psvr2-eye-gaze.md)
- [PS VR2 gaze-driven foveation](macos-psvr2-gaze-foveation.md)

The standard FB and FB + META paths have been validated on PS VR2 hardware
through `monado-service`. The implementation remains opt-in at build time
(`XRT_FEATURE_OPENXR_FB_FOVEATION` and related options, default-OFF) pending
standards/upstream review of the Metal companion. Metal is the only backend that implements swapchain
foveation; Vulkan, D3D and OpenGL clients get no foveation yet. Compact depth
coordinates also need to be audited before depth submission is combined with
the new foveated swapchain path.

## External Wine, OpenVR and SteamVR applications

The [2026-10-14 Alyx xrizer startup investigation](macos-alyx-xrizer-startup.md)
identifies and fixes a recursive session-read deadlock during graphics-device
replacement. The reviewed cleanup and Claude's later property fixes are committed;
the combined DLL is installed and user-operated gameplay succeeds. Remaining
frame pacing is tracked in the [gameplay evidence](macos-steamvr-keyed-ownership-followup.md).

Wine/OpenVR compatibility is developed outside Monado in
[NikNakk/macos-wine-xr](https://github.com/NikNakk/macos-wine-xr).
The native arm64 Monado service remains the headset runtime/compositor, while
the external project owns the Windows/Wine graphics binding, transport,
OpenComposite/xrizer integration, launch tooling and game-specific policy.

```text
Windows VR application
       |
    Wine / D3D11
       |
  macos-wine-xr
       |
 generic macOS Metal resource handoff
       |
 native monado-service
       |
     PS VR2
```

This separation is deliberate: Monado should understand Metal textures,
IOSurfaces and shared synchronization primitives, but should not contain
translation-layer-specific or game-specific behavior.

SteamVR Home remains an experiment in the external compatibility layer rather
than a Monado runtime target. Recreating Valve's compositor is not a goal.

## What is left

### Major capability gaps

The [PS VR2 panel mapping experiment](macos-psvr2-panel-mapping.md)
adds opt-in 10-bit calibrated presentation through the native Metal target.
For now the standard macOS transfer curve looks acceptable at 8 and 10 bits,
so it stays off by default. Headset photometry and native HDR signalling are
still open.

1. **Reliable PS Sense 6DoF**
   - validate the integrated joint + EKF path in dynamic, two-controller OpenXR sessions;
   - confirm world alignment, reacquisition, shutdown and validity expiry on hardware;
   - measure latency/jitter and display load before considering default enablement.

2. **Passthrough / mixed reality**
   - replace the fisheye approximation with calibrated camera geometry;
   - align camera timing and pose with the HMD and add camera reprojection;
   - add projected passthrough, style controls and depth-aware occlusion.

3. **Eye tracking and foveation**
   - broaden gaze-accuracy validation; fixed FB and eye-tracked META foveation
     already have native diagnostic hardware evidence;
   - validate actual foveated rendering in Unity or Unreal, then investigate
     Wine graphics-backend support;
   - add a foveation backend for non-Metal clients (for example
     `XR_FB_foveation_vulkan`);
   - validate lazy/private gaze activation and lifetime;
   - integrate the standards-facing path into Chromium;
   - audit compact depth coordinates;
   - refine and upstream the Metal rendering companion.

4. **SteamVR/OpenVR compatibility breadth**
   - reduce game-specific shims;
   - improve real controller mappings and OpenVR interfaces;
   - harden the working SteamVR Home path: checkerboards, pacing and startup diagnostics.

### Runtime quality and platform completeness

5. **Tracking-space UX**
   - reliable local-floor/stage behaviour: runtime floor calibration of the
     managed STAGE via `monado-ctl --floor-eye-height`
     ([floor calibration](macos-floor-calibration.md), PS VR2-validated);
   - recenter and persisted calibration;
   - opt-in [WSI play-area editor and boundary overlay](macos-play-area.md), with physical headset validation pending.

6. **Compositor/presentation robustness**
   - finish client-side compositing: hardware-validate handoff between hosted
     clients, pause hidden presenters, handle overlays, Wine and Chromium, then
     make it the default;
   - validate the existing opt-in shared tracking path more broadly;
   - continue reducing pacing sensitivity and late-frame artefacts;
   - harden depth reprojection;
   - verify hot-plug, display-mode changes, sleep/wake and long sessions;
   - keep multi-client/resource ownership predictable.

7. **OpenXR breadth and conformance**
   - run the applicable Khronos conformance/CTS coverage;
   - increase layer/extension coverage where real clients require it;
   - add regression tests around acquire/wait/release, session transitions,
     swapchain lifetime and macOS IPC/graphics sharing.

8. **Remaining PS VR2 hardware integration**
   - expose useful headset/controller state such as battery/wear state where
     available;
   - cleanly integrate headset audio/microphone selection;
   - investigate headset haptics and richer Sense features where practical.

### Making it usable by other people

9. **Packaging and diagnostics**
   - signed/notarized runtime installation;
   - runtime registration and launchd setup without manual commands;
   - a small settings/diagnostics surface for device state, logs and recenter;
   - remove dependence on development-only environment-variable forests.

10. **CI, documentation and upstreamability**
    - keep the macOS and Linux Monado CI builds green;
    - add targeted CI for the engine/browser/wrapper forks where practical;
    - maintain known-good cross-repository revisions;
    - split generally useful macOS/OpenXR work from PS VR2-specific changes so
      patches can be reviewed or upstreamed independently.

## Local workspace layout

Reorganised on 2026-10-09. One Monado build folder, with the Wine-side projects
and the Windows install outside this checkout:

| Path | Contents |
| --- | --- |
| `build/arm64` | Service, native OpenXR client, tests and `psvr2-openxr-test` (RelWithDebInfo, PS VR2 and PS Sense on). The LaunchAgents run this build. |
| `build/x86_64` | x86_64 OpenXR client for Wine (`openxr_monado` only, hardware drivers off). It must carry the same git tag as the service. |
| `build/openvr-legacy-unity` | The legacy Unity OpenVR proxy, built by `scripts/macos/build-wine-openvr-legacy-unity-proxy.zsh`. |
| `~/Code/monado-upstreaming` | Clean upstream Monado checkout for preparing merge requests, starting with the cross-platform bug fixes. Not a build or test location for this fork. |
| `~/Code/macos-wine-xr` | The Wine/XR bridge. `build-in-process/` holds its driver and in-process runtime builds. |
| `~/Code/dxmt` | DXMT (`NikNakk/dxmt`); `codex/cross-process-presentation-hardening` is the current local branch. Built in `build/` against the CrossOver runtime as its Wine SDK; see the bridge's `docs/steamvr-home.md`. |
| `~/Code/dxmt-toolchains` | LLVM 15 (x86_64) for building DXMT. Meson refuses it inside the DXMT tree. |
| `~/Code/perfetto-sdk-v58.2` | Hash-pinned Perfetto v58.2 C++ SDK and macOS trace processor for `XRT_FEATURE_MACOS_PERFETTO` builds, from `scripts/macos/prepare-perfetto.py`; see [Perfetto tracing](macos-gpu-sync-perfetto.md). |
| `~/Code/xrizer` | xrizer (`NikNakk/xrizer`), used by `scripts/macos/rebuild-xrizer.zsh`. |
| `~/Code/wine-crossover` | CrossOver 26.3 FOSS Wine: `sources/`, `build/`, `deps-x86_64/`, and `runtime/`, the patched Wine tree with DXMT installed. |
| `~/Windows` | The SteamVR rig: `prefix/` (Steam, SteamVR, Half-Life: Alyx, Hyperbolica), `bin/wine-crossover-dxmt`, `run-steam.zsh` (Steam with the XR environment, no SteamVR), `run-mwxr.zsh` (SteamVR; both default to the PS VR2), `stop-steamvr.zsh`, `make-apps.zsh` (builds `Steam.app` and `SteamVR.app` in `~/Applications` around the two launchers), and run logs in `logs/`. |
| `~/Windows/openvr-runtimes` | xrizer and OpenComposite, provisioned by `scripts/macos/provision-{xrizer,opencomposite}.zsh` and installed per game by the `install-*-game.zsh` scripts (default prefix `~/Windows/prefix`). |
| `~/Code/psvr2-datasets/passthrough/calibration-guide` | Passthrough calibration reports and `passthrough-candidate-v1.json`. |
| `~/Code/monado-2-archive` | Evidence logs cited by the bridge's SteamVR notes, uncommitted patches from retired checkouts, and the pre-reorganisation LaunchAgent plists. |

`scripts/macos/rebuild-both` rebuilds both Monado builds and restarts the
service only if it was running. Add **`--install-local`** to install the native
runtime to `~/.local/monado-psvr2` and register the rebuilt service with this
machine's preferred opt-in settings. Preview with
`python3 scripts/macos/install-local-preferences.py`. See the
[local profile and audit](macos-service-direct-xpc.md#personal-rebuild-and-install-mode-2026-10-25).
The LaunchAgent is installed with
`build/arm64/src/xrt/targets/service/monado-service-xpc-control install`
(logs in `~/Library/Logs/Monado/`). A fresh install writes lifecycle settings;
since 2026-10-25, reinstalls preserve existing environment preferences. The
earlier installed agent had these added back:

- `PSVR2_SENSE_6DOF=1`, with the mode-4 calibration and camera streams;
- `XRT_FLOOR_EYE_HEIGHT_M=1.75`;
- the PS VR2 and PS Sense timing traces, written to `~/psvr2-trace`.

Rerun `install` after moving the build. The current local calibration settings
are `XRT_FLOOR_EYE_HEIGHT_M=1.72`, `XRT_FLOOR_ALIGN=1`,
`XRT_PSSENSE_STAGE_RECENTER=1` and a 1000 ms hold. See the
[configuration repair](macos-floor-calibration.md#installed-service-configuration-repair-2026-10-25).

xrizer registration and SteamVR share the prefix's `openvrpaths.vrpath`.
Valve's loader uses the first runtime entry. `install-xrizer-game.zsh install`
puts xrizer first and keeps SteamVR's entry, and `restore` removes xrizer.
The bridge's SteamVR launcher puts SteamVR first again, so rerun the xrizer
install after a SteamVR session.

If the CrossOver Wine tree moves again, delete `$TMPDIR/winetemp-*` before the
next start. CrossOver's loader caches an absolute `ntdll.so` link there, keyed
by the loader binary rather than its path, so after a move Wine fails with
"could not load ntdll.so".

Dated records elsewhere in these notes still name the earlier folders.
`build-wine` became `build/arm64`.
`.build/in-process-native-hardware-current/monado-x64` became `build/x86_64`.
`.build/steamvr-crossover` became `~/Windows`, with its Wine tree moved to
`~/Code/wine-crossover/runtime`.
`.build/in-process-openxr-study` became `~/Code/macos-wine-xr`.
`.build/passthrough-calibration-guide` moved to `psvr2-datasets`.
The other `build-*` and `.build/*` folders, the Wine 11.10 rig included, were
deleted. Their branches remain in the respective repositories.

## Branch map

Use these as the current mental model rather than assuming every experimental
branch is an alternative complete port:

- **`macos-upstream-clean`** — current integration branch and source of truth
  for the broad macOS runtime. `macos-wine-openvr-legacy-unity` is an older target.
- **`claude/game-mode-priority-issue-xkx6m7`** — client-side compositing
  development history; the implementation is integrated, with multi-client
  handoff still awaiting hardware validation.
- **`macos-pssense-6dof`** / **`claude/pssense-mr2940-evaluation`** — Sense
  optical development and evaluation history. The latest joint + EKF path is
  now ported here for opt-in hardware testing; default enablement remains gated.
- **`macos-psvr2-camera-calibration`** — earlier camera/calibration work that
  underpins the Sense branch.
- **`macos-depth-aware-reprojection`** — development history for depth-aware
  reprojection; the integration branch already contains the usable depth path.
- **`standards/khr-generic-controller`**, **`standards/fb-foveation`** and
  **`standards/fb-foveation-metal`** — standards-facing slices, now merged into
  the integration branch; kept as smaller review units for upstreaming.
- Older `macos-wine-*`, Metal-array, service-XPC, timing and presentation
  branches should be treated primarily as development history unless a specific
  experiment still refers to them.

The tracker in [macos-port-tracker.md](macos-port-tracker.md) is the shorter
branch-oriented companion to this document.

## Upstream sync

The 2 January 2027 sync, on `integration/upstream-v26.0.0`, merges the
v26.0.0 release (`bd5168b59`) onto `3e89760d3`. It covers the 23 commits after
`70160224c`: the rewritten EuRoC player and recorder, a generic RealSense
frameserver, the windowed clock skew tracker reset fix and the release notes.
Nothing under `ipc`, `compositor`, `state_trackers/oxr`, `targets/service` or
the PS VR2, PS Sense and remote drivers changes.

Decisions in this merge:

- The fork's constellation tracker is kept whole. `8d0415397`, EuRoC recording
  from the tracker, needs the deferred sensor fusion classes and is deferred
  with them.
- The new recorder and player store LED lensing, so its data type comes across
  from `a5bd91f98`. The tracker does not apply it.
- `88dd39fc2`, the quaternion short path in the pose-prior check, is now
  applied as its own commit with a test. Only the single-camera path calls
  that check. The joint path, which `PSVR2_SENSE_6DOF=1` turns on, does not.

Sense recordings, against `3e89760d3` with `constellation_replay`:

- Joint path: all 111 recordings give byte-identical output, 607,822 poses.
- Single-camera path, with the tool changed locally to allow it: 16 recordings
  were tried. Most are unchanged or nearly so. `20261005-174149-ld-record-check`
  goes from 4766 to 6431 poses, but the median distance from the joint solution
  grows from 2.0 mm and 0.66 degrees to 9.6 mm and 4.34 degrees.
  `20261004-000909-distance` gains 198 poses, with a mixed effect on accuracy.
  The short path is correct, but the looser LED count allowed for a pose that
  matches its prior needs review before anyone relies on this path.

Results: the full-feature arm64 build passes all 112 tests, and a Debug build
with assertions also passes 112. Neither build has compiler warnings from the
merged files. Threshold XR replays of the two release-style builds give the same
OpenXR input hashes on Metal and Vulkan. Open Brush, Half-Life 2 VR and Google
Earth VR score at least 0.9991 SSIM in every view. The native Alyx input probe
and the x86-64 client in the D3D11 probe pass. Linux, Windows and Android
builds, frame timing and a headset run remain pending.

The 25 December 2026 sync, on `integration/upstream-20261225`, merges GitLab
`main` through `70160224c` onto `macos-upstream-clean` at `5e3201335`. It
builds on the 17 December candidate, so it covers
all 173 commits since `ce2b721eb`: allocation collections and system contexts
from that candidate, then the 61 commits after `f00d9558b`. Those add I/O cache
profile overrides and generation checks in `xrSyncActions`, non-zero device ID
checks, IMU sources, exception guards in the shared utilities, IPC space
reference fixes, view-space projection timewarp and Tracy 0.15.0.

Decisions in this merge:

- Upstream now warps view-space projection layers against the eye pose instead
  of the head's world pose. The fork's depth reprojection, ASW and quad-view
  inset paths follow the same rule. A graphics test covers it with ASW off and
  forced.
- Compatibility binding tables stay in the I/O cache snapshot next to
  upstream's new profile overrides. Per-application LOCAL recentering and the
  managed-stage floor are kept.
- The PS Sense tracker, EKF, LED model and opt-in policy are unchanged, as in
  the [November ledger](macos-upstream-merge-review-2026-11.md#tracking-and-compatibility-decisions).
  The upstream commits below are now ancestors but their tracker changes are
  not in the tree.

| Commits | Deferred change |
| --- | --- |
| `55a136fce`, `139b3dc21`, `5582dd7b0`, `d724cfe77`, `a4a0141ff`, `7a53ace26`, `9ea013343`, `cdfc87345`, `01b46365f`, `07c0fe1c9`, `89b021cdd`, `af1691c73`, `5a94cf174` | Solver precision, manifolds, keyframe seeding and grouping, rig calibration readiness and other fusion changes through `f00d9558b`. |
| `f45527896`, `cb3ec097e` | Rift CV1 controller constellation tracking and the IMU extrinsics prior, which need the deferred tracker API. |
| `7447516b1`, `ac407bb02`, `ef300b7dc`, `c82005bb9`, `5fbb774fc`, `a0a390eee` | Gravity match filtering, divergence reset, accelerometer bias limits, saved live IMU calibration, last-seen pose and calibration thread fixes. |
| `a5bd91f98`, `324b492f1`, `0fc08373f` | Touch LED lensing, dataset LED model format and the rerun 0.45 update. |
| `88dd39fc2` | Quaternion short path in the pose-prior check. The fork's `check_pose_prior` has the same omission, so this one is worth evaluating against the Sense recordings on its own. |

Results: the full-feature arm64 build passes all 110 tests, and the
default-options build, which keeps assertions on, also passes 110. Ubuntu 24.04
ARM64 passes all 72 with no compiler warnings. The x86-64 OpenXR client and the
opt-in hosted compositor build, and the latter's local session test passes. The
IPC protocol changed, so deploy the service and clients together. Live
service/client use, Windows and Android CI, and a headset run remain pending.

The 26 November 2026 sync merges 50 commits from GitLab `main` through
`ce2b721eb` into `macos-upstream-clean`. It adopts tracking-origin IDs and
space management, service-reported device capabilities, a shared IPC time
epoch, and compositor prediction and Rift CV1 display timing updates. The
existing PS Sense joint tracker, EKF, LED model and opt-in policy are retained.
The upstream constellation fusion migration and associated Rift default
change remain deferred. The independent Sense constellation reconstruction
experiment was retired.

The ARM64 build passes all 103 configured tests, the x86-64 OpenXR client
builds successfully, and Ubuntu 24.04 ARM64 passes all 67 configured tests
with no compiler warnings. The IPC changes require matching service and
client builds when deployed.

The [2026-11-15 consolidation and upstream integration](macos-upstream-review-2026-11-15.md)
merges the session/Ceres/simulator and committed quad-view work, followed by
upstream `9dc151cd2`, on `integration/macos-upstream-2026-11-15`. The established
Sense tracker, calibration and LED policy are preserved; coupled tracking changes
remain explicitly deferred. Native and x86-64 builds pass, with 98/98 native
tests including isolated service recovery, 62/62 Linux tests and 5/5 no-Ceres
tracking checks. The tested result is fast-forwarded
locally into `macos-upstream-clean`, with the review branch retained. Existing
uncommitted investigations and installed runtimes are preserved.


The [2026-11-02 upstream integration](macos-upstream-merge-review-2026-11.md)
merges GitLab `main` through `db1903bd4`, resolving the 19 conflicted files
from 93 new upstream commits. It adopts shutdown/IPC, generated-binding,
manifest and Vulkan improvements while deliberately deferring the coupled
constellation fusion/API migration and legacy-table removal. Production Sense
joint/EKF tracking, calibration, illumination and settings are unchanged.
The native and x86-64 client builds pass; macOS passes 94/94 tests including
isolated GPU service recovery, and Linux passes 58/58. The subsequent
[source-check cleanup](macos-upstream-contribution.md#formatting-and-metadata-cleanup-2026-11-02)
fixes formatting and Monado metadata; CI uses an explicit license scope that
preserves historical archives unchanged. Nothing is installed or pushed;
matching service/client/proxy rebuilds and a user-operated headset check are
required before deploying this source.


The 2026-10-21 [generic-controller comparison and upstream merge](macos-upstream-generic-controller.md)
was prepared on `codex/upstream-generic-controller` from the WSI
fragment-output branch and is now integrated via `b3ad95b0b`. It adopts upstream's generated action/rebinding system
through `9fd3968ba`, preserving two generic fallback behaviors, Sense LED-space
tracking and opt-in defaults. The eight I/O-cache commits now carry remaining
compatibility mappings in a service-selected, pointer-free cache snapshot.
Automated validation and the user-operated headset gate are recorded in the review.
That review record predates its integration; it did not itself install or push a runtime.


On 2026-10-07, `macos-upstream-clean` merged GitLab upstream `main` through
`ec188bb13` in merge commit `753698f92`, with no merge conflicts. The eight
new commits replace thread naming with a current-thread API, correct WMR
distortion coordinates and remove its view-Y overrides, make 13-bit sign
extension portable, expose SteamVR lighthouse `IVRDriverInput_005`, and size
SLAM tracking by the cameras actually played back. The fork's passthrough and
floor-calibration workers were updated to the replacement thread-naming API.
The macOS `.build/native-service-check` build succeeded and all 45 CTest
suites passed (shared-memory, socket-security and remote-layer tests required
a rerun outside the sandbox). Headset validation and Linux CI for this sync
remain pending.

On 2026-10-03, `macos-upstream-clean` merged GitLab upstream `main` through
`22d5c936c` (2026-10-02), preserving existing commit history. The ten new
commits add configurable remote-HMD resolution and null-compositor frame rate,
use the HMD's per-view resolution in the null compositor, correct SteamVR
lighthouse pose-time units, and add runtime checks and static-analysis fixes.
The macOS `.build/native-service-check` build succeeded and all 35 CTest suites
passed (three IPC/layer suites required a rerun outside the sandbox). Headset
validation and Linux CI for this follow-up remain pending.

The integration branch was forked from upstream at `ac3f23f71` (2026-03-31).
Upstream `main` up to `045931d12` (2026-09-30) has been merged on
`macos-upstream-sync-2026-10`; it builds and passes tests on Linux, and
awaits macOS CI and a headset run before it replaces the integration branch.
Server shutdown retains the three-second graceful-exit window, then stops all
client loops and cancels/disconnects Windows pipe I/O before joining threads.
Joined slots become `READY`, so teardown cannot join them twice. A delayed
client startup cannot override a shutdown request. Regression tests cover
blocked readers, repeated shutdown and threads that have not started yet; the
Windows test also exercises a real synchronous named pipe.

Points that change behaviour or need checking on hardware:

- **PS Sense** now uses upstream's rewritten driver: constellation (optical)
  tracking support, USB, clock sync, factory IMU calibration, corrected
  grip/aim poses and a Touch-controller binding profile. Our generic, simple
  and optional Index profiles remain, and synthetic position and the arm
  model still apply when constellation tracking is not in use (the PS VR2
  builder does not add the controllers to a constellation tracker). The
  driver now requires Ceres: `brew install ceres-solver`, otherwise
  `XRT_BUILD_DRIVER_PSSENSE` is silently off. Check 3DoF orientation, the
  grip/aim offsets and the synthetic modes on hardware.
- **Compositor**: the shared render code moved to `auxiliary/render` with a
  pipeline cache. Depth reprojection, Metal foveation and the identity
  distortion bypass were carried over; the layer shader also gained
  upstream's chroma key, inset blending and frustum rejection. Check depth
  reprojection and foveated layers on hardware. The layer UBO is 63,536
  bytes, close to the 64 KiB limit, so a static assert guards it.
- **PS VR2 prediction**: dead reckoning now reports failure instead of
  asserting; the driver falls back to the latest SLAM pose. With our IMU
  FIFO index fix this is not expected in normal running.
- `macos-pssense-6dof` keeps its own optical frontend (M1/M2/M3) and IMU EKF.
  An offline comparison against upstream's sliding-window fusion (MR 3015,
  not yet merged upstream) found the same pose coverage and similar accuracy:
  upstream was modestly better on some consistency metrics, at about 300x the
  cost and with a Ceres dependency. Upstream's Ceres frontend (MR 2940, in
  this merge) was not benchmarked. See
  [the evaluation](https://github.com/NikNakk/monado/blob/codex/pssense-upstream-fusion-evaluation/doc/macos-pssense-upstream-fusion-evaluation.md).
  The 2026-10-04 selective port now brings its joint frontend and EKF forward
  onto the newer tracker API, preserving the Ceres per-camera fallback. See
  [the completed integration](macos-pssense-6dof-integration.md).


### PS VR2 eye-gaze calibration tuning

The PS VR2 eye tracker can use the standard `XR_EXT_eye_gaze_interaction` path on macOS.
The gaze interface is provisioned by default and activates lazily when a tracking feature is
requested; `PSVR2_GAZE_STREAMS=1` is no longer required. The driver loads the Sony calibration blob from
`~/Library/Application Support/monado/psvr2/eye_calibration.bin` when present.

Small residual user-specific calibration errors can be corrected without modifying that blob:

```sh
export PSVR2_GAZE_YAW_OFFSET_DEG=0
export PSVR2_GAZE_PITCH_OFFSET_DEG=0
export PSVR2_GAZE_YAW_GAIN=1.0
export PSVR2_GAZE_PITCH_GAIN=1.0
```

Use offsets for a roughly constant displacement across the field of view. Use gains only when the
centre is approximately correct but error grows toward the edges. The gain range is intentionally
clamped to 0.5–1.5.

### IPC security and contribution follow-up

Native macOS socket clients now have a kernel-verified UID/PID separate from
application metadata. Socket lifetime locking preserves live endpoints and
recovers stale sockets. XPC pending-resource quotas and 60-second expiry apply
to both the direct service and standalone probe; the ownership-bypassing
runtime broker override is retired. Compatibility-bridge authentication and
transport policy are maintained in the external macOS Wine XR repository. See [the XPC ownership note](macos-service-direct-xpc.md#per-client-ownership-and-pending-resource-limits).

CI now checks formatting, spelling and REUSE metadata, builds both upstream
Android ABIs, and runs the macOS default/all-feature configurations on macOS 14
and 15. Native macOS tests exercise the actual XPC registry and private-layer
context/host lifecycle. These checks do not replace headset or Wine application
validation. [The upstream contribution preparation](macos-upstream-contribution.md)
contains the proposed review units and draft changelog text; human DCO
certification remains a prerequisite for upstream submission.


The compositor-on-CA-thread variants tested on
`codex/cadisplaylink-compositor` were retired after a deferred run-loop follow-up
also failed to improve physical timing. Ordinary CA pacing and client-hosted
compositing remain. Passive callback and renderer-stage diagnostics are retained;
see the [final experiment decision](macos-psvr2-timing-diagnostics.md#deferred-run-loop-results-and-retirement).


Five alternating static UE runs per mode on `codex/cadisplaylink-compositor`
favour ordinary CA pacing over compositor execution on the CA callback thread
(mean physical cadence 108.96 vs 102.03 Hz). A deferred follow-up also failed to improve physical timing; the experimental
dispatch and switch were removed. Game Mode was
unconfirmed and moving-head validation remains pending. See the
[five-pair evidence](macos-psvr2-timing-diagnostics.md#five-alternating-pairs-with-fully-buffered-traces--2026-10-03).


A separate hosted UE policy check confirms `ext_darwinbg=1` and priority 4 on
all sampled service threads while UE's compositor threads retain priority 97.
Shared-event readiness waits are active. Client-hosted rendering is retained;
the next architecture priority is removing synchronous pose IPC through shared
tracking state and local prediction, with source-age validation. See the
[follow-up evidence](macos-psvr2-timing-diagnostics.md#deferred-run-loop-results-and-retirement).

## Shared tracking follow-up (2026-10-03)

`codex/macos-shared-tracking` implements opt-in PS VR2 shared tracking for the
client-hosted compositor (`XRT_MACOS_SHARED_TRACKING=1` in the client).
It publishes raw SLAM/gyro/prediction state at USB ingestion and uses the same
future-pose predictor in the client, removing that compositor query's synchronous
IPC dependency. The service still owns tracking and the general space graph.
Full macOS build and all 36 CTests pass. Five alternating static captures per path reduce median run pose-query p99
from 0.185 to 0.016 ms, but physical timing does not consistently improve.
Moving-head smoothness and Linux CI remain unvalidated. Keep it opt-in.
See the [design and freshness limits](macos-client-compositor-design.md#shared-ps-vr2-tracking-experiment--2026-10-03).

Moving-head shared-tracking validation is prepared for the user to run later.
The version-2 trace adds actual sensor receipt/device-clock evidence and returned
poses. A static preflight verified buffering and exact physical pose-target joins;
movement and confirmed Game Mode transitions remain untested. Earlier fully
buffered claims require qualification because some writers still flushed
periodically; these are now corrected. See the
[capture protocol and preflight evidence](macos-psvr2-timing-diagnostics.md#prepared-moving-head-freshness-capture--2026-10-03).

The first buffered moving-head shared-tracking capture is now analysed. Local
pose queries remain fast (p99 0.011 ms) during substantial rotation and observed
service background/menu policy transitions. Internal SLAM disagreement p95 is
0.209 degrees at the pose target and 0.226 degrees at physical presentation,
but rare receipt gaps reach 63 ms and physical gaps 142 ms. The largest physical
hitch occurs after Metal completion while CA callbacks remain on cadence,
with matching drawable backpressure. The user confirms Game Mode in the first
and last thirds and reports improvement, but persisting judder of a different
quality. Keep the path opt-in. Next isolate delayed presentation of completed frames,
rather than treating this result as proof that service acquisition must move.
See the [moving-head evidence](macos-psvr2-timing-diagnostics.md#first-buffered-moving-head-shared-tracking-run--2026-10-03).

Completed-frame presentation diagnostics now join GPU completion to physical
output, with passive scheduled-callback and service AppKit-pump traces. The
moving-head run has 94 frames displayed >20 ms after GPU end, while the largest
pause clears after two old frames rather than producing a persistent latency
ratchet. Capture now acknowledges flushes before UE teardown and checks source
health before measurement. Static lifecycle checks pass; the next moving-head
capture is prepared. See the
[investigation and capture command](macos-psvr2-timing-diagnostics.md#completed-frame-presentation-investigation--2026-10-03).

## Current plan, 2026-10-08

- Controller integration has sustained game use; do not repeat the completed
  combined-default smoke test as a prerequisite. Preserve the opt-in gate.
- Continue presentation-stall diagnosis and hosted-client handoff/teardown work.
- Check fork formatting with CI-pinned clang-format and cmakelang, update this
  roadmap, and publish the integration branch for Linux/macOS CI after the
  October 7 upstream merge. Hardware regression of that merge remains separate.
- Calibrated PS VR2 camera-only and camera-plus-scene passthrough are visually
  confirmed with service compositing, and blended hosted compositing also passes.
  Camera rotational reprojection now has user-confirmed camera/virtual
  alignment during yaw, pitch and roll with hosted compositing at `3d6f136e5`.
  Rotation now defaults on with valid calibration, and both compositor modes
  automatically load a serial-bound user calibration from `psvr2/passthrough.json`.
  The user confirmed the defaults check and reports latency feels fine on
  2026-10-09. Formal header/exposure timing and latency measurements remain a
  later follow-up; see the [validation and calibration plan](macos-psvr2-passthrough.md#validation-and-calibration-plan-2026-10-08).
- Validate fixed then eye-tracked foveation in Unity or Unreal; Wine requires
  rendering-backend work as well as extension transport. See the
  [framework plan](macos-openxr-foveation.md#framework-and-wine-validation-plan-2026-10-08).
- MR !3029 (0A, IPC shutdown) is merged. The active upstream topic is 0C,
  the dead-reckoning FIFO edge fix, on `codex/dead-reckoning-fifo` in the separate
  upstreaming checkout. 0B is parked for macOS service/XPC work; a standalone
  Linux change needs a concrete reproducer. See the
  [upstream progress record](macos-upstream-contribution.md#upstream-progress-2026-10-15).

Passthrough calibration now has a [live USB capture guide](macos-psvr2-passthrough-calibration.md)
and the previously uncommitted mode-4/BC4 comparison tooling from the separate
Sense checkout. Eight new positions support 2x lower-camera transfer with a
half-pixel principal-point offset. The opt-in runtime mapping now has a positive
camera-only and blended-scene visual results; full-field coverage, measured alignment and latency
remain work (2026-10-08).


**2026-10-10 SteamVR three-image trial:** an opt-in service Metal allocation
and latest-completed scheduling path now matches SteamVR's three fixed
resolve-image handles. Producer and service GPU waits remain intact. Both
architectures build and all 48 runnable tests pass (one optional test skips);
fixed-allocation copy and three-image zero-copy hardware trials are pending.
See the [trial procedure](macos-psvr2-timing-diagnostics.md#three-image-steamvr-compatibility-prepared-2026-10-10).

**2026-10-12 three-image offscreen comparison:** real shared-Metal arrays and
composed GPU pixel checks pass with both image counts. Four paired 1200-frame
runs show similar submission, acquisition and latch timing, with no additional
three-image starvation. Both modes repeat some offscreen frames; physical
presentation and SteamVR remain user-run gates. See the
[comparison and headset runner](macos-three-image-comparison.md).

The subsequent [real SteamVR-backend resolve test](macos-steamvr-resolve-copy-test.md)
exports runtime-owned images to a separate Windows writer and verifies composed
stereo pixels: four-image fallback makes 36 per-eye copies over 18 frames;
three-image mode makes zero. Actual SteamVR and physical acceptance remain the
[user-run hardware gates](macos-gpu-sync-hardware-tests.md).


**2026-10-10 SteamVR synchronization follow-up:** moving copy destination
waits before source ownership is user-reported as definitely better, with
occasional black frames and no checkerboards so far. Remaining waits are
sampled inside Wine. Bounded Wine ownership-history diagnostics are built,
tested and installed for the next full Wine-prefix restart; live processes
were left running. Keep current DXMT during this investigation, then migrate
to its hardened cross-process presentation build as a separate matched-build
trial. See [the ownership investigation](macos-psvr2-timing-diagnostics.md#wine-ownership-history-prepared--2026-10-10).

### GPU synchronization first-run checkpoint (2026-10-11)

The native Metal/MoltenVK harness and targeted failed-wait/quarantine fixes are
implemented. This initial checkpoint is superseded by the service and headset
follow-up below; M1/M2 were not complete at that checkpoint. The
[completion report](macos-gpu-sync-completion.md) gives the current status. See [the checkpoint](macos-gpu-sync-first-run.md)
for scoped commits, evidence, every exit criterion and required follow-up tests.

### Headset-free GPU service follow-up (2026-10-11)

`XRT_COMPOSITOR_FORCE_DEBUG_IMAGE=1` selects the existing offscreen target.
The isolated simulated-HMD runner now exercises real native Metal OpenXR and
Vulkan rendering, timeout/kill recovery, concurrent healthy frames and retained
quarantine. See [the follow-up](macos-gpu-sync-service-tests.md) for commands,
A–B–B–A measurements and remaining teardown, budget and timing limits.

### PS VR2 GPU synchronization hardware follow-up (2026-10-11)

Both native service fault suites pass on the physical 4000×2040, 120 Hz headset:
missing-signal loss in 501 ms, killed-client replacement in 165 ms, concurrent
healthy physical presentation and retained failed storage without service restart.
A separate 42 ms presentation gap remains; user-worn visual and sustained-load
validation are pending. Tested HEAD `8ba2bf496` plus the recorded working tree.
See [the hardware evidence](macos-gpu-sync-service-tests.md#ps-vr2-hardware-follow-up--2026-10-11).

### Matched native GPU synchronization presentation comparison — 2026-10-11

Four 7,200-frame PS VR2 A–B–B–A runs with diagnostic readbacks/per-image logging
disabled show similar ordinary cadence (~119.5 Hz) and slightly lower median
frame-to-display latency with the fixes. Rare gaps were slightly worse in the
modified samples: 39 versus 33 long intervals, maximum 33 ms versus 25 ms.
Background activity varied; no causal or strict tail non-regression conclusion
is established. Current sources/build and the installed service were restored.
See [the matched hardware comparison](macos-gpu-sync-headset-comparison.md).

### Chromium GPU synchronization M3 (2026-10-12)

Chromium commit `956c93da4c1` preserves unresolved write fences across queries,
fails missing-mailbox queries and cancels Metal submissions on session/context
retirement. Fifteen actual SharedImage/Dawn/ANGLE tests and eleven real Metal
waiter tests pass; restoring the old query behavior makes four regressions fail.
M3's six criteria now pass for the tested offscreen routes: both rebuilt-browser
video/failure cases, four differing-eye GPU pixel cases and matched A–B–B–A
measurements pass. Both failure runs preserve 1,200 independent native frames
without a service restart. Throughput stays near 60 XR callbacks/s; median CPU
readiness/IPC changes are about 0–1 µs. Latch distributions overlap, with no
statistical tail guarantee. All 69 native tests pass. XRMediaBinding sparse
layers, production sandbox compatibility and physical presentation remain
unverified; the earlier native-only device-loss startup is an unresolved
platform/runtime observation. See the
[M3 completion evidence and reproduction record](macos-gpu-sync-chromium.md).

### Wine/DXMT GPU synchronization M4 (2026-10-12)

The genuine Windows x86-64 D3D11/DXMT producer now passes all sixteen native
fault/reuse scenarios twice (**32/32**) against the native Vulkan fixture.
Both native control variants pass 16/16. Nominal-thermal A–B–B–A checks all
2,880 normal transfers, with about 134 µs additional median Wine readiness
cost in the matched upload workload; completed-handoff medians move in the
opposite direction, so no causal presentation claim is made. No additional
production synchronization changes were needed. M4's synthetic contract gates
pass; production Wine OpenXR/service failure recovery, SteamVR and physical
presentation remain separate. Chromium's inherited cleanup is committed and
its incremental build plus focused fixtures pass. See the
[M4 evidence, limits and reproduction record](macos-gpu-sync-wine.md).

### Cross-stack GPU synchronization M5 (2026-10-12)

The headless M1–M5 contract investigation is complete for its tested routes.
Native/Wine stress checks 48,000 exact GPU transfers; extended ANGLE/Dawn stereo
and reuse checks pass, with balanced claims and complete joined traces. All 69
native tests, 15 SharedImage tests and 11 waiters pass. Two separate 20 s paired
comparisons record nominal thermal state, workload differences and substantial
variation; an isolated ~37 ms offscreen renderer stall remains unexplained.
The long run found a fixture trace-scope defect: page-level DevTools tracing
omitted the XR utility. Browser-level tracing fixes it without changing GPU
synchronization or relaxing loss checks. SteamVR ownership/deployment, Game Mode,
drawable acquisition, production Wine recovery and physical presentation remain
separate limits. See the [M5 report and reproduction](macos-gpu-sync-cross-stack.md).

### Common Chromium / Monado tracing (2026-10-12)

The [runtime sandbox narrowing](macos-chromium-runtime-sandbox.md) now passes
19 resolver cases, three Seatbelt boundary cases, actual sandboxed ANGLE/Dawn
stereo pixels, GPU/decoder recovery with an independent native client, and a
Meta simulator smoke test. Runtime/dependency files and selected IPC endpoints
are exact grants; simulator permissions are conditional. Physical presentation
remains unverified.

The authorised M3 investigation now has an opt-in native SDK backend, readiness
and ownership events, presentation callback observations and paired CSV/Perfetto
regression checks. Chromium's eleven real-Metal/SQL tests pass. Native capture and
real offscreen service faults pass; explicit clock snapshots/manifests fix a
sleep-time epoch mismatch when joining captures. Actual Dawn/ANGLE handoff
validation passes in M3; physical-display tracing migration remains open. See the
[implementation and results](macos-gpu-sync-perfetto.md).

### Native GPU synchronization M1–M2 completion — 2026-10-11

The allocation-estimate review follow-up now sums every requested mip level and
rounds compressed dimensions to whole blocks before admission. Its three new
regression cases and all 68 native CTests pass; raw `doc/results/` captures are
ignored by Git. See the [completion report](macos-gpu-sync-completion.md).

The native milestones now include the 6 ms readiness cutoff, per-client/global
pre-import storage budgets, finite consumer waits, bounded display-link/GPU
teardown and real in-flight producer/consumer lifetime tests. Full integration
CTest passes 70/70; repeated new GPU cases pass 30/30; sustained concurrent
stress verifies 24,000 transfers over 92 seconds. Real service quota exhaustion
retains seven failed clients, rejects additional imports, preserves healthy
rendering and admits replacement without a restart. Normal-path costs are
quantified in the [completion report](macos-gpu-sync-completion.md), with every
M1/M2 criterion and hardware/thermal limitations. Chromium and Wine development
remain deferred pending separate authorization.

## Guided controller survey (2026-10-25)

`psvr2-openxr-test --controller-survey NEW-DIRECTORY` now guides both hands
through 28 placement/occlusion trials, recording invalid poses and recovery as
well as successful tracking. The preparation helper pairs the labels with a
service CTD recording for calibration/solver replay. Native tests pass; headset
validation remains pending. See [the protocol and commands](macos-pssense-controller-survey.md).

### Guided survey wearer follow-up (2026-10-25)

The first wearer run reached the right-hand ready screen after collecting the
left trials. Version 2 adds a fixed blue forward cross, stable target previews
for glancing, hand selection, and optional passthrough in the preparation helper.
All ten application test cases pass; wearer validation of the new guidance is
pending. See [survey evidence and options](macos-pssense-controller-survey.md).

### Guided survey mode-4 camera fix and reset (2026-10-25)

The survey's missing passthrough was a missing mode-4 source delivery path;
that lower stereo pair now feeds the existing BC4 transport without switching
away from controller tracking. Solid target boxes and the service's one-second
Options reset are enabled in the prepared survey profile. Focused tests pass;
wearer validation remains pending. See [version-3 evidence and limits](macos-pssense-controller-survey.md#version-3-mode-4-passthrough-and-options-reset).
