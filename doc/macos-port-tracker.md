<!--
Copyright 2026, Collabora, Ltd.
Copyright 2026, Nick Kennedy

SPDX-License-Identifier: BSL-1.0
-->

# macOS Port Tracker

**2 January 2027 — [upstream v26.0.0](macos-port.md#upstream-sync).**
`integration/upstream-v26.0.0` merges the release onto `3e89760d3`. Joint PS
Sense tracking is unchanged in 111 recordings. Headset evaluation is pending
and the installed stack is unchanged.

**25 December 2026 — [upstream sync](macos-port.md#upstream-sync).**
`integration/upstream-20261225` includes upstream `70160224c` and the
17 December candidate. PS Sense tracking is unchanged. Keep the new service
and its clients together. Headset evaluation is pending and the installed
stack is unchanged.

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

**17 December 2026 — [upstream integration candidate](macos-port.md).**
`integration/upstream-20261217` includes upstream `f00d9558b`, macOS
allocation collections and system-context teardown. The standalone compute
fix is on `fix/compute-scanout-row` at `b2b222522`. Keep the new service
and its clients together. The installed stack is unchanged.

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

The [26 November loader repair](macos-service-direct-xpc.md#foveation-runtime-loader-repair-2026-11-26)
restores the active `integration/foveation-image-maps` native install at
`v25.1.0-2746-g4bdc82e50`. The installed client and service pass offscreen.

The 26 November 2026 GitLab sync brings `macos-upstream-clean` through
`ce2b721eb`. PS Sense continues to use the established opt-in joint tracker
and EKF. The independent constellation experiment was retired. See the
[upstream sync record](macos-port.md#upstream-sync).

**22 November 2026: WSI is the default presenter**, with native as the
explicit passthrough fallback. See
[the selector](macos-wsi-migration.md#wsi-default-22-november-2026).

The [20 November native presentation feedback change](macos-psvr2-timing-diagnostics.md#native-presentation-feedback--20-november-2026)
decouples prediction calibration from tracing, adds ordered display-generation
feedback and observes a provisional baseline separately from extra refreshes.
The legacy EMA still drives prediction; split prediction and headset acceptance
remain pending. Presentation scheduling and the opt-in guard policy are retained.

The [17 November Sense confirmation retry](macos-pssense-occlusion.md#recorded-prior-reproduction-and-confirmation-retry-17-november)
addresses a recorded live-prior confirmation loop. The follow-up also refreshes
alignment after filter resets. Offline recovery and focused tests improve/pass;
startup tradeoff and hardware/Linux validation remain.
Service/native and Wine runtimes are installed at `v25.1.0-2701-gc777eeb73`
for the user-operated check, preserving saved preferences.

The [17 November Sense LED model comparison](macos-pssense-led-model-comparison.md)
finds no replacement benefit from PSVR2Toolkit's new table on eight recorded
sessions. Our measured correction fits better for both hands in all eight;
no runtime/default or installed-settings change is made.

The [31 October acquisition-phase candidate](macos-wsi-acquire-phase.md)
tested render-entry rather than post-submit acquisition for graphics WSI.
Headset pilots did not support it (more source reuse, one unexplained
game-side Metal abort), and its code was removed on 7 November.

A [2026-11-11 all-1.0 rate-map control](macos-psvr2-gaze-foveation.md#all-10-rate-map-control-2026-11-11)
adds a cached identity-map mode to the diagnostic and a simulated-HMD off/on/on/off
GPU comparison, isolating map binding from reconstruction. One/four-pass tests
on Apple M5 find no consistent GPU penalty above run-to-run variation. It changes
no runtime defaults or installed service settings.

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

The [2026-10-25 application-owned gaze investigation](macos-app-owned-foveation-investigation.md)
compares the existing EXT gaze path with Valve FB/META and Windows VRS.
An engine prototype is recommended before changing the validated Metal path;
no runtime or installed configuration changes were made.
For native Alyx specifically, the follow-up instead recommends its existing
application-directed FDM plan: implement OpenVR centres in xrizer and pass-end
Vulkan density-map offsets in KK, replacing the private gaze handoff.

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
now attributes substantial sampled Home ownership to WaitGetPoses overlap.
The subsequent [vsync trial](macos-steamvr-vsync-trial.md) removes notification
gaps but does not resolve loaded Home acquisition stalls. The experiment is
removed; no synchronization policy or visual fix is promoted.
Re-analysis finds SteamVR starting at 90 Hz and Home holding the token in
WaitGetPoses until its next frame; a refresh-rate and handoff trial is built.
Root cause of Home's three-refresh cadence: DXMT D3D11 textures answered
D3D10 interfaces, so SteamVR treated Home as D3D10 and never measured its GPU
time; Home's auto-fidelity then ran at maximum resolution. DXMT `8624164`
fixes the classification; Home settles at about 114 frames/s.

See the [2026-10-03 inherited compositor audit](macos-inherited-compositor-audit.md)
for this investigation's changes, additional defects and selective upstream
restoration changes. Diagnostic readbacks are now opt-in and format/usage
checked, pose selection follows upstream on all platforms, and Apple alpha
behavior is limited to macOS. The user confirmed the output-barrier fix with
readbacks off; residual-stall work and Linux CI remain separate.

> **2026-10-02 Wine hardware gate:** the experimental in-process runtime passed
> PS VR2 runtime-owned 2D/array image pixel checks and Opaque hello_xr. Hosted
> compositing initializes inside Wine, but currently runs at 60 Hz on the 120 Hz
> display. Visual confirmation and full-rate validation remain pending. See
> [the hardware evidence](macos-wine-in-process-endpoint.md#ps-vr2-hardware-gate-2026-10-02).

This is the concise branch-oriented companion to
[macos-port.md](macos-port.md). The main document is the authoritative
high-level status/roadmap.

## Current integration branch

The [2026-11-15 consolidation and upstream integration](macos-upstream-review-2026-11-15.md)
merges the session/Ceres/simulator and committed quad-view work, followed by
upstream `9dc151cd2`, on `integration/macos-upstream-2026-11-15`. The established
Sense tracker, calibration and LED policy are preserved; coupled tracking changes
remain explicitly deferred. Native and x86-64 builds pass, with 98/98 native
tests including isolated service recovery, 62/62 Linux tests and 5/5 no-Ceres
tracking checks. The tested result is fast-forwarded
locally into `macos-upstream-clean`, with the review branch retained. Existing
uncommitted investigations and installed runtimes are preserved.


The native GPU startup resource-lifetime race is fixed. Native three/four-image
headset comparisons pass; the new presentation latency guard remains opt-in
because successful one-refresh drains can rebound and cost cadence. See the
[hardware ledger](macos-gpu-sync-hardware-tests.md).

Opt-in `XRT_MACOS_SIGNPOST=1` now exposes the common GPU tracing observations
to Instruments, with synthetic metadata parity and offscreen runtime validation.
The physical Instruments recording remains pending; see the
[capture workflow](macos-gpu-sync-perfetto.md#native-instruments-signposts-2026-10-12).

The integration includes the
[failed CADisplayLink-owned compositor experiment](macos-cadisplaylink-owned-compositor-experiment.md).
Only its diagnostics and evidence remain; callback/deferred CA rendering modes
were rejected and removed. The historical run tables and failed-experiment
record are carried with the runtime corrections.

- Repository: [NikNakk/monado](https://github.com/NikNakk/monado)
- Integration branch:
  [`macos-upstream-clean`](https://github.com/NikNakk/monado/tree/macos-upstream-clean)
- Integration target confirmed by the user on 2026-10-03. The prior remote
  head `08619006b` is an ancestor of `codex/macos-shared-tracking` with no
  divergence. The integration carries the intervening upstream sync and
  per-thread scheduling fix, followed by the tracking, pose, image-reuse,
  output-barrier and diagnostics work. Shared tracking stays opt-in.
- Canonical upstream remains the Monado project on freedesktop.org.

The [2026-11-02 upstream integration](macos-upstream-merge-review-2026-11.md)
merges 93 new commits through `db1903bd4`, resolving 19 conflicted files.
Production Sense joint/EKF tracking is unchanged: the coupled upstream tracker
migration and legacy-table removal are explicitly deferred. Upstream shutdown,
IPC, generated-binding, manifest and Vulkan improvements are included. Native
and x86-64 client builds pass; macOS passes 94/94 tests and Linux 58/58. See the
review for validation details. The subsequent
[source-check cleanup](macos-upstream-contribution.md#formatting-and-metadata-cleanup-2026-11-02)
passes local formatting and source-license checks while preserving historical archives.
Nothing is installed or
pushed; headset validation and matching protocol rebuilds precede deployment.


The 2026-10-21 [generic-controller comparison and upstream merge](macos-upstream-generic-controller.md)
was prepared on `codex/upstream-generic-controller` from the WSI
fragment-output branch and is now integrated via `b3ad95b0b`. It adopts upstream's generated action/rebinding system
through `9fd3968ba`, preserving two generic fallback behaviors, Sense LED-space
tracking and opt-in defaults. The eight I/O-cache commits now carry remaining
compatibility mappings in a service-selected, pointer-free cache snapshot.
Automated validation and the user-operated headset gate are recorded in the review.
That review record predates its integration; it did not itself install or push a runtime.

- Historical October 7 sync: `macos-upstream-clean` merged GitLab `main` through
  `ec188bb13` on 2026-10-07 in `753698f92`, without conflicts. The fork's
  passthrough and floor-calibration workers now use upstream's replacement
  thread-naming API. The macOS service check build and all 45 CTest suites
  passed (three suites needed a rerun outside the sandbox); headset validation
  and Linux CI remain pending. See [Upstream sync](macos-port.md#upstream-sync).
- Local cleanup branch sync: `macos-upstream-clean` merged GitLab `main` through
  `22d5c936c` (2026-10-02) on 2026-10-03, without rebasing. The macOS service
  check build and all 35 CTest suites passed; headset validation and Linux CI
  for this follow-up remain pending.
- Upstream sync: `main` up to `045931d12` (2026-09-30) is merged on
  `macos-upstream-sync-2026-10`, pending macOS CI and a headset run; see
  [Upstream sync](macos-port.md#upstream-sync).

The integration branch carries the broadest native Apple Silicon runtime,
PS VR2 HMD, Metal/IOSurface sharing, launchd/XPC service, depth, passthrough,
eye gaze and Chromium work. Wine/OpenVR compatibility has been split into
[NikNakk/macos-wine-xr](https://github.com/NikNakk/macos-wine-xr).

It also carries the standards-facing slices, merged in this order:

- [`standards/khr-generic-controller`](https://github.com/NikNakk/monado/tree/standards/khr-generic-controller)
  — `XR_KHR_generic_controller` for PS Sense, Touch-family and Index devices
  (opt-in: `XRT_FEATURE_OPENXR_INTERACTION_KHR_GENERIC`).
- [`standards/fb-foveation`](https://github.com/NikNakk/monado/tree/standards/fb-foveation)
  — `XR_FB_swapchain_update_state`, `XR_FB_foveation` and
  `XR_FB_foveation_configuration` resolved into the backend-neutral
  `xrt_foveation_state`.
- [`standards/fb-foveation-metal`](https://github.com/NikNakk/monado/tree/standards/fb-foveation-metal)
  — the Metal backend: experimental `XR_MNDX_foveation_metal`, compositor
  remap of the rate map, packed multi-view support, and runtime-owned
  `XR_META_foveation_eye_tracked`.

Client-side compositing from `claude/game-mode-priority-issue-xkx6m7` is
present in this integration branch; multi-client hardware validation remains.

All foveation options are opt-in at build time (default OFF). Fixed FB
foveation works without eye tracking; META eye-tracked foveation uses
runtime-private PS VR2 gaze. Both are hardware-validated through
`monado-service`.

The branch has macOS and Linux build/test CI workflows; the macOS PS VR2
diagnostics workflow also compiles and tests each standards slice with its
options enabled.

## Current validated capabilities

- Native Apple Silicon `monado-service` and OpenXR runtime.
- Native PS VR2 HMD discovery, display output and 6DoF head tracking.
- Vulkan/MoltenVK compositor with native Metal/CAMetalLayer presentation.
- CADisplayLink pacing is the default after corrected native headset captures
  and heavy Unreal/Game Mode testing (2026-10-03). CV remains an explicit and
  automatic creation fallback. Fully buffered hosted UE physical presentation favours CA under load
  (105.18 vs 100.08 Hz); 90 Hz remains untested; see [the default decision](macos-psvr2-timing-diagnostics.md#cadisplaylink-promoted-to-default--2026-10-03).
- Native Metal OpenXR clients.
- IOSurface and shared-Metal cross-process graphics transport.
- Launchd/XPC service activation and Metal shared-event support.
- `XR_KHR_composition_layer_depth` plus experimental depth-aware reprojection.
- Native application/engine validation through Unity/Open Brush, Unreal Engine,
  Godot, Chromium WebXR and SwiftXR/SwiftXRShell.
- Native PS Sense HID path for 3DoF, inputs and haptics.
- `XR_EXT_eye_gaze_interaction` on PS VR2 with lazy activation and optional
  user calibration.
- Opt-in (build-time) standard `XR_FB_foveation` /
  `XR_FB_foveation_configuration` and runtime-owned
  `XR_META_foveation_eye_tracked` for Metal clients through
  `XR_MNDX_foveation_metal`, validated on PS VR2 via `monado-service`
  (2026-09-29).
- Opt-in in-process client compositing (`XRT_MACOS_CLIENT_COMPOSITOR=1`),
  hosted by the service through `CALayerHost`: Unreal holds 120 Hz under Game
  Mode (2026-09-30).

## Implemented, awaiting hardware validation

- Native diagnostic `--blendmode Opaque|AlphaBlend` selection, with runtime
  capability checks and transparent projection background for AlphaBlend.
  See [the diagnostic commands](macos-port.md#openxr-and-compositor-features).
  Meta simulator AlphaBlend passes without Metal validation; enabling validation
  reproduces its IOSurface storage-mode assertion natively (2026-10-02).

- Hosted-client handoff that follows the service's focus, and passthrough
  camera frames shared with in-process clients (Game Mode branch). The
  2026-10-01 hardening uses read-only consumer descriptors, hides on session
  teardown without event polling, and gives hosted bindings explicit ownership.
  See [the design note](macos-client-compositor-design.md#ownership-and-teardown-hardening-2026-10-01).

- `XR_FB_passthrough` from the stock-headset BC4 cameras, composited in the
  final Metal presentation pass. An opt-in transferred calibration mapping now
  replaces the approximation; [camera-only and blended-scene service compositing are visually confirmed](macos-psvr2-passthrough-calibration.md#calibrated-blended-scene-visually-confirmed-2026-10-08).
  Blended hosted compositing also passes. The 2026-10-09 defaults check passes,
  and latency now feels fine to the user; formal measurements remain follow-up.
  Camera rotational
  reprojection defaults on with valid calibration after the user confirmed
  camera/virtual alignment during yaw, pitch and roll with hosted compositing
  at `3d6f136e5`. Both compositor modes automatically load a serial-bound user
  calibration from `psvr2/passthrough.json`; the tested calibration is installed locally.
- Opt-in `XR_KHR_generic_controller` mapping for PS Sense.
- Per-image foveation map association for sparse/re-submitted frames and
  foveated projection layers in the layer squasher (unit-tested; see
  [the foveation design note](macos-openxr-foveation.md#not-yet-validated-on-hardware)).

## Active side branches

### PS Sense optical 6DoF

The [2026-10-04 integration](macos-pssense-6dof-integration.md) ports
`claude/pssense-mr2940-evaluation` at `e54478a16` and its uncommitted runtime
hookup from `~/Code/monado`. The joint solver + EKF is available here with
`PSVR2_SENSE_6DOF=1` and an explicit calibration path. Optimised runtime builds,
local tests and byte-identical recorded-session replay pass. OpenBrush and
10–20 minute game sessions are user-confirmed; broader hardware coverage and
the latest Linux CI remain pending. The note includes launch commands and
retains the source's calibration/tracking evidence.

- [`macos-pssense-6dof`](https://github.com/NikNakk/monado/tree/macos-pssense-6dof)
- [tracking notes](https://github.com/NikNakk/monado/blob/macos-pssense-6dof/doc/pssense-optical-tracking.md)
- [camera calibration notes](https://github.com/NikNakk/monado/blob/macos-pssense-6dof/doc/psvr2-camera-calibration.md)

Ongoing development remains separate; the opt-in runtime port is integrated.
Camera calibration, LED phase/bootstrap, multi-camera solving and EKF have
recorded-session evidence. Sustained two-controller OpenXR tracking, alignment,
reacquisition and teardown need hardware validation before default enablement.

### Earlier camera calibration

- [`macos-psvr2-camera-calibration`](https://github.com/NikNakk/monado/tree/macos-psvr2-camera-calibration)

Historical/base work for the current optical tracking branch.

### Depth development history

- [`macos-depth-aware-reprojection`](https://github.com/NikNakk/monado/tree/macos-depth-aware-reprojection)

The useful depth path has since been integrated into the main macOS integration
branch. Keep this branch mainly for development history/comparison.

## Immediate priorities (updated 2026-10-08)

1. Finish formatting/documentation cleanup and publish the October 7 upstream
   integration for Linux/macOS CI; complete its headset regression separately.
2. Continue presentation-stall diagnosis and hosted-client handoff/teardown
   validation. Shared tracking remains opt-in.
3. Sense combined defaults have already been used in games for 10–20 minutes,
   confirmed by the user. Broaden reliability coverage without repeating this
   completed gate as outstanding work.
4. Camera-only and blended calibrated passthrough are visually confirmed with
   service compositing; blended hosted compositing also passes. Measure timing
   and quantify residual error after the positive hosted rotation check.
   Metric alignment and edge coverage remain separate checks.
5. Validate fixed and eye-tracked foveation in Unity or Unreal, then investigate
   Wine graphics-backend integration.
6. Continue Chromium graphics sharing, OpenXR regression coverage and packaging.
7. MR !3029 (0A) is merged. Prepare 0C, the dead-reckoning FIFO edge fix,
   on `codex/dead-reckoning-fifo` from upstream `8b259763f`. Defer 0B to macOS
   service/XPC work; preserve existing Linux connection policy. See the
   [upstream progress record](macos-upstream-contribution.md#upstream-progress-2026-10-15).

## Related repositories

See the main status document for descriptions and branch details. The principal
companion repositories are:

- [Open Brush / Unity](https://github.com/NikNakk/open-brush)
- [Godot](https://github.com/NikNakk/godot)
- [Unreal Engine](https://github.com/NikNakk/UnrealEngine)
- [Chromium](https://github.com/NikNakk/chromium)
- [SwiftXR](https://github.com/NikNakk/SwiftXR)
- [SwiftXRShell](https://github.com/NikNakk/SwiftXRShell)
- [xrizer](https://github.com/NikNakk/xrizer)
- [macOS Wine XR](https://github.com/NikNakk/macos-wine-xr)
- [BasaltVR](https://github.com/NikNakk/BasaltVR)
- [GAV PSVR2 Player for macOS](https://github.com/NikNakk/gav-psvr2-player-mac)
- [PSVR2Toolkit](https://github.com/NikNakk/PSVR2Toolkit)

## Detailed runtime documents

- [OpenXR foveation architecture](macos-openxr-foveation.md)
- [PS VR2 eye gaze](macos-psvr2-eye-gaze.md)
- [PS VR2 gaze-driven foveation](macos-psvr2-gaze-foveation.md)
- [Client-side compositing for Game Mode](macos-client-compositor-design.md)
- [Game Mode and cross-process layer hosting](macos-remote-layer-hosting.md)
- [Environment toggle inventory](macos-env-toggles.md)
- [macOS direct service XPC](macos-service-direct-xpc.md)
- [PS VR2 timing diagnostics](macos-psvr2-timing-diagnostics.md)
- [PS VR2 judder evidence](macos-psvr2-judder-evidence.md)
Wine/OpenVR implementation notes and the preserved embedded implementation now
live in [NikNakk/macos-wine-xr](https://github.com/NikNakk/macos-wine-xr).

Older Metal-array, service-XPC, timing and presentation branches should
generally be considered development history unless a specific experiment still
references them.

## IPC hardening and upstream preparation

The security follow-up verifies native socket peer identity, locks socket
lifetimes and bounds pending XPC resources. Compatibility-bridge transport
authentication now belongs to the external `macos-wine-xr` project. The
former external-broker runtime override is retired.

Contribution checks (on `standards/*` pull requests and manual runs only) and
Android/macOS version coverage are automated. Hardware
regression runs remain user-owned. Human DCO sign-offs
and upstream MR-specific changelog filenames remain submission prerequisites;
see [the contribution preparation](macos-upstream-contribution.md).


### Clean service build follow-up, 2026-10-01

Removed dormant Unix-channel framing references to deleted fields. Clean
service/XPC targets and three IPC regression suites pass. Wire commands and
schemas are unchanged. See [the validation note](macos-service-direct-xpc.md#clean-unix-channel-build-validation-2026-10-01).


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

The next moving capture stopped at its health gate because both sensor streams
were silent. Service-only tests reproduce this without UE, including with camera
and gaze disabled. A user power-cycle/reconnect restores tracking, and the full
warmup/measurement/post-window buffered UE preflight now passes. The cause of the
original stream loss remains unresolved; moving capture 03 is prepared. See the
[recovery evidence](macos-psvr2-timing-diagnostics.md#missing-tracking-during-capture-02--2026-10-03).

The recovered moving run is analysed: 117.59 Hz physical cadence versus 10–12
UE frames/s, fast local poses, but repeated completed-frame presentation stalls
and persisting subjective movement jumpiness. Rotation-only timewarp leaves
source-view translations uncorrected; compare a high-FPS or translation-isolating
scene before attributing regular jumps to the predictor. See the
[second moving capture](macos-psvr2-timing-diagnostics.md#recovered-second-moving-head-capture--2026-10-03).

The UE low-cost A/B raises application FPS to roughly 56–63 and reduces subjective
jump size, but tracking/presentation stalls persist. It exposes an existing
compute-renderer target-pose override: raw local queries may be accurate but
discarded for recent projection layers. Actual renderer orientations require
validation, and correcting macOS target selection is the next concrete step.
See the [A/B evidence](macos-psvr2-timing-diagnostics.md#ue-workload-ab-results-and-effective-timewarp--2026-10-03).

The macOS compute target-pose override is fixed: a low-cost UE preflight matches
actual renderer orientations to the fresh query on all 609 compared frames.
Build, all 36 macOS CTests and 15 Python checks pass; Linux behaviour is retained
but Linux CI and moving-head subjective validation remain pending. The next
workload pair keeps Game Mode on throughout and does not rely on speech cues.
See the [fix and capture commands](macos-psvr2-timing-diagnostics.md#fresh-scanout-target-fix--2026-10-03).

The user confirms regular judder is gone with fresh target poses; occasional
stalls and partly black frames/noise persist. Shared-event waits are active.
Local Metal swapchains now also enable the service path's GPU-read completion
guard before application reuse. Actual guarded returns and build/tests pass;
visual corruption confirmation is pending. See the
[handoff evidence](macos-psvr2-timing-diagnostics.md#moving-head-confirmation-and-local-metal-image-reuse--2026-10-03).

The user confirms the local Metal GPU reuse guard removes the black corruption.
Both it and the fresh-target fix are visually validated in the tested UE path;
occasional stalls remain unresolved. See the
[confirmation](macos-psvr2-timing-diagnostics.md#user-confirms-image-reuse-correction).

## Sense follow-up: Linux CI and Rift isolation (2026-10-04)

The Linux job compiled but failed its warning gate on new replay/test code;
those warnings are fixed without relaxing the gate. Formatting and license
checks pass locally, as do all 44 macOS CTest suites. The Rift driver/builder and
original optimizer remain unchanged by the Sense integration, and an explicit
caller flag now prevents inherited Sense joint settings from switching Rift to
the experimental worker. See the [audit and validation](macos-pssense-6dof-integration.md#linux-ci-warning-fixes-and-rift-isolation-audit-2026-10-04).
Linux rerun and Rift hardware validation remain pending.

## Sense application milestone: OpenBrush (2026-10-04)

The user confirms successful 3D painting in OpenBrush, the first non-test
application validation of integrated Sense 6DoF. This is a historical milestone:
the October 5 profile/reacquisition work and October 8 confirmation of 10–20
minute game sessions supersede its initial reliability status.
See the [application evidence](macos-pssense-6dof-integration.md#first-non-test-application-openbrush-2026-10-04).


## Wine application follow-up (2026-10-09)

SteamVR Home and Settings/other menus now work, as reported by the user.
Occasional checkerboards in both direct Wine OpenXR Hyperbolica and the
SteamVR-driver Home path, variable Home pacing, a failed recenter attempt,
and a non-fatal startup dialog remain open. CEF causality and the dialog's
exact wording are unconfirmed. See the
[report and investigation boundaries](macos-psvr2-timing-diagnostics.md#wine-application-follow-up--2026-10-09).

The service now implements an opt-in right Sense Options hold to recenter
managed STAGE independently of app bindings/focus; floor height is preserved.
The companion driver-only gesture is removed. See
[configuration and validation](macos-floor-calibration.md#runtime-stage-recenter-gesture-2026-10-09).


A 2026-10-10 standalone GPU regression confirms premature completion signaling
in DXMT's protected D3D11 context. The fork now locks full `Signal`/`Wait`
operations; the matched old build fails and the corrected build passes. The
verified DLL is installed for fresh Wine launches. Headset results remain
pending; see the [fence evidence](macos-psvr2-timing-diagnostics.md#dxmt-protected-context-fence-ordering--2026-10-10).


The first D3D11-only deployment regressed Steam/SteamVR launch through a missing
WineMetal presentation export. A complete matching set now passes standalone
presentation, cross-process fixture pixel capture and the fence regression,
and is installed. Fresh Steam/SteamVR confirmation remains pending. See the
[dependency correction](macos-psvr2-timing-diagnostics.md#wine-presentation-dependency-mismatch--2026-10-10).


The 00:22 follow-up still shows black frames and adds dashboard/Steam-logo panel
failures. The broader DXMT library deployment has been rolled back to the
prior baseline; its fence patch remains in source only. The rebuilt driver now
queues sync-mutex release after source reads but before runtime frame commit.
Both dashboard recovery and visual benefit need a fresh user-run launch; see
[the handoff and rollback](macos-psvr2-timing-diagnostics.md#earlier-sync-handoff-and-presentation-rollback--2026-10-10).


The fresh 00:33 session confirms the early-handoff driver but still produces
black frames: ReleaseSync itself takes up to 193 ms in sampled calls. A minimal
DXMT build based on the old presentation baseline now reinstates the proven
fence locks and adds bounded ReleaseSync phase timing. All three isolated
checks pass and the matching modules are installed; a fresh user launch is
needed for those diagnostics. See the
[current evidence](macos-psvr2-timing-diagnostics.md#early-handoff-build-loaded-black-frames-persist-2026-10-10).


**2026-10-10 SteamVR three-image trial:** an opt-in service Metal allocation
and latest-completed scheduling path now matches SteamVR's three fixed
resolve-image handles. Producer and service GPU waits remain intact. Both
architectures build and all 48 runnable tests pass (one optional test skips);
fixed-allocation copy and three-image zero-copy hardware trials are pending.
See the [trial procedure](macos-psvr2-timing-diagnostics.md#three-image-steamvr-compatibility-prepared-2026-10-10).

**2026-10-12 three-image offscreen comparison:** actual three/four shared-Metal
arrays and composed pixel checks pass. Paired 1200-frame runs show no additional
three-image starvation or material timing penalty in this small native workload.
Headset and SteamVR validation remain pending; see the
[results and user-operated headset runner](macos-three-image-comparison.md).

The [SteamVR backend GPU test](macos-steamvr-resolve-copy-test.md) also confirms
cross-process runtime-image export and two fewer backend copies per stereo
frame, with correct composed pixels. Actual SteamVR/headset deployment remains
pending; [hardware instructions](macos-gpu-sync-hardware-tests.md).


SteamVR copy-source ownership is shorter and user-reported as improved;
black frames remain. Wine ownership-history diagnostics are installed for the
next full prefix restart. Current DXMT stays in place; hardened presentation
migration is a separate follow-up. See
[the evidence and next capture](macos-psvr2-timing-diagnostics.md#wine-ownership-history-prepared--2026-10-10).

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

Follow-up: the [Chromium runtime sandbox narrowing](macos-chromium-runtime-sandbox.md)
closes the tested isolated-endpoint coverage gap with actual sandboxed
ANGLE/Dawn pixels, recovery and Meta smoke results, plus negative permission
tests. Headset acceptance remains separate.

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

### Alyx direct xrizer startup — 2026-10-14

The apparent exit was a recursive session-read deadlock during graphics restart.
The fix and reviewed cleanup are committed in xrizer; Claude's later property
fixes are retained. The combined installed DLL at `1eb76cd` passes 97 Wine tests
(2 ignored), with the deadlock regression 10/10. User-operated gameplay now
succeeds; remaining frame pacing is under investigation. See the
[startup investigation and cleanup](macos-alyx-xrizer-startup.md) and
[gameplay/pacing evidence](macos-steamvr-keyed-ownership-followup.md).

## Sense occlusion follow-up (2026-10-25)

The installed LaunchAgent's missing automatic floor/Options settings are also
restored at 1.72 m eye height and a one-second hold. Persistent reinstall now
preserves saved environment preferences; see the
[configuration repair](macos-floor-calibration.md#installed-service-configuration-repair-2026-10-25).
`rebuild-both --install-local` now offers a personal opt-in runtime install and
service profile restoring the previously selected Sense and GPU preferences;
the [audit and usage](macos-service-direct-xpc.md#personal-rebuild-and-install-mode-2026-10-25)
distinguish the prepared profile from the currently loaded settings.

Native Alyx run logs distinguish right HID failures/reconnects from optical
visibility/reacquisition gaps. Ongoing-loss and application-pose diagnostics plus
an opt-in bounded IMU fallback are prepared. See the [evidence, implementation
and user-operated capture](macos-pssense-occlusion.md). Hardware and Linux CI
validation remain pending; the isolated Alyx runtime has not been replaced.

## Guided Sense survey (2026-10-25)

The PS VR2 test app has a guided placement/occlusion capture mode with per-phase
pose data and optional matched service CTD preparation. See [instructions and
validation](macos-pssense-controller-survey.md). No calibration is automatically
fitted; the first wearer-operated recording remains pending.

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
