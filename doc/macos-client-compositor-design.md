<!--
Copyright 2026, Nick Kennedy

SPDX-License-Identifier: BSL-1.0
-->

# macOS: client-side compositing for Game Mode

**17 December 2026 — integration branch.** On
`integration/upstream-20261217`, the IPC client creates the system context
before the device list and passes it to the hosted compositor. The hosted
client is attached to that same system before session creation. Context
teardown releases the compositor before the space overseer and devices.
The hosted client and local-session tests passed. Game Mode on the headset
has not been retested with this branch.

**Status (2026-09-30):** phase 1 measured; phase 2 implemented and
hardware-validated under Game Mode with Unreal; phase 3 handoff implemented
but not yet run on hardware; phase 4 not started. Opt-in with
`XRT_MACOS_CLIENT_COMPOSITOR=1`. See [Phase 2 status](#phase-2-status-2026-09-29).
The design evidence comes from `macos-layer-host-probe`; see
[`macos-remote-layer-hosting.md`](macos-remote-layer-hosting.md) for every
measurement cited below.

## Problem

When a game has Game Mode, macOS backgrounds `monado-service` from outside the
process (`ext_darwinbg=1`: RunningBoard or gamepolicyd). Every thread in the
service is clamped to priority 4 and moved to E-cores. That includes the
compositor, the IPC threads and the PS VR2 driver threads. XPC importance and
`ProcessType` cannot undo an external background request, so the XPC
importance lease, the captured-context adoption and the `Adaptive` default did
not help, and have been removed.

The only processes Game Mode favours are the game and its coalition. Anything
the headset needs frame by frame must therefore run in the game's process.

## Evidence

From the probe (PS VR2, 119.88 Hz):

| Question | Result |
| --- | --- |
| Does Game Mode throttle a LaunchAgent host? | Yes: 97 → 4 as soon as the game is fullscreen, `ext_darwinbg=1`, for the whole session. |
| Can the throttled host still render? | No: 23 frames submitted in 58 s under load. |
| Can the game render to the headset through the host? | Yes: through `CAContext`/`CALayerHost`, 0.51 % long intervals and 15 ms latency with the host throttled throughout. |
| Does cross-process hosting cost anything? | Not measurably: same intervals and latency as a direct window (unloaded). |
| Can clients be handed off seamlessly? | Yes: every switch is one refresh period. |
| Does the handoff depend on the host? | Client-driven visibility makes the switch independent of it. Leaving two hosted layers unhidden costs about a frame, so the hybrid protocol below has the host arm and tidy. |

### Real service under Unreal with Game Mode (2026-09-29)

A background `--role query` log during an Unreal session (service pid 15173,
game pid 15044, 2 s samples):

- Windowed: service `ext_darwinbg=0 adaptive=1 adaptive_important=1`, game
  `game_mode=off`.
- Fullscreen from 23:59:27: game `game_mode=on`, service `ext_darwinbg=1`,
  **while still `adaptive_important=1`**. The service held an importance boost
  the whole time and was backgrounded anyway. This is direct confirmation that
  an XPC importance boost cannot override the external background request.
- The service returned to `ext_darwinbg=0` within 2 s of the game exiting.

About 21 s into Game Mode, Unreal aborted. `xrWaitSwapchainImage` →
`ipc_call_swapchain_wait_image` returned `XRT_TIMEOUT` ten times in about 1 s,
and Unreal's OpenXR plugin treats that as fatal ("Failed to wait on acquired
swapchain image"). The wait is a round trip to the throttled service. So
throttling does not only cause judder: any per-frame IPC call can stall long
enough to kill the app. That is further reason why swapchain waits, frame
timing and pose queries all have to become local to the client.

**Interim workaround.** Game Mode is opt-out per app through its `Info.plist`.
Setting `LSSupportsGameMode` (and `GCSupportsGameMode`, which the probe's game
bundle sets to true) to false in a VR build should keep macOS from engaging
Game Mode, and so from backgrounding the service. Verify with the same policy
log: the game should stay at `game_mode=off` in fullscreen.

## Architecture

Today:

```text
game process                          monado-service (throttled under Game Mode)
------------                          -------------------------------------------
OpenXR state tracker                  multi-client compositor (comp_multi)
Metal client compositor  -- IPC -->   main compositor (Vulkan distortion/timewarp)
xrWaitFrame, poses        -- IPC -->   comp_window_macos -> CAMetalLayer -> PS VR2
                                      PS VR2 driver (USB, SLAM, IMU)
```

Proposed:

```text
game process (Game Mode, unthrottled)        monado-service
-------------------------------------        --------------
OpenXR state tracker                          device drivers (PS VR2 USB/SLAM/IMU)
in-process system compositor                  publishes tracking into shared memory
  comp_multi + comp_main (Vulkan)             headset NSWindow: one CALayerHost per client
  hosted presenter: CAMetalLayer in a         handoff controller (arm / tidy)
  CAContext, id sent to the service           session, focus and lifecycle management
poses read from shared memory      <- shm --  own compositor for service-rendered content
```

In short: each client composites and presents its own frames. The service keeps
the headset window and hosts each client's layer. The service stays in charge of
devices, sessions and focus, but nothing per-frame waits on it.

## Components

### 1. In-process compositor in the client

`ipc_client_instance.c:create_system_compositor()` currently calls
`ipc_client_create_system_compositor()`, which forwards every compositor call
to the service. On macOS, when hosted compositing is available, it instead
creates the same stack the in-process build uses (`target_instance.c` calls
`comp_main_create_system_compositor(head, …)`), with `head` being the IPC HMD
device:

- `comp_main` (Vulkan/MoltenVK distortion and timewarp) and `comp_multi`
  (app pacing, layer latching) run in the client. The existing per-frame IPC
  (`compositor_predict_frame`, `compositor_wait_frame`, `layer_sync`, swapchain
  import) disappears for this client.
- Swapchains are native to the client. The Metal client compositor wraps
  `comp_main` directly, and the IOSurface import happens in-process, with no
  Metal XPC broker.
- Distortion comes from `xrt_device_compute_distortion()` over IPC, once, when
  the distortion mesh is built.
- The compositor thread keeps the existing time-constraint policy (35/70 % of
  the period). In the game's process that is honoured (probe: priority 97
  throughout).

The in-process compositor itself is already proven on macOS: the
`-DXRT_FEATURE_SERVICE=OFF` build (direct Metal swapchains) has been run on
hardware and is built in CI (see `macos-openxr-foveation.md`). What is new is
combining it with IPC devices in one build. Today `XRT_FEATURE_SERVICE` chooses
at compile time between an IPC runtime and a fully in-process one (including
the device prober). The hosted build needs both at run time: devices, sessions
and focus from the service, with `comp_main` and the direct Metal swapchain path
linked into the runtime library and created in the client.

### 2. Hosted presenter (client side)

`comp_window_macos.m` currently creates the `NSWindow` and owns the
presentation pipeline: CVDisplayLink pacing, the Vulkan → Metal shared-event
handoff, the single pending present job, the drawable slot and
`afterMinimumDuration`. Split it into:

- **presenter core**: everything from the Metal textures to
  `presentDrawable`, independent of where the layer lives;
- **window target** (today's behaviour, used by the service and as fallback);
- **hosted target**: creates the `CAMetalLayer` inside a container layer on a
  `CAContext` (`contextWithCGSConnection:CGSMainConnectionID() options:@{}`),
  sends the `contextId` to the service, and shows or hides the container on
  handoff commands.

The client uses the headset's `CGDirectDisplayID` (from the service) for its
CVDisplayLink, so pacing is unchanged.

### 3. Display host (service side)

The service keeps creating the headset `NSWindow` (same configuration as now).
Its root layer holds:

- one `CALayerHost` per attached client, hidden unless that client is shown;
- the service's own `CAMetalLayer`, used when the service itself renders
  (launcher/home content through today's path, or no client attached).

The service's own compositor stops rendering while a client owns the display.

### 4. Handoff protocol (hybrid)

The service decides focus, so it starts each switch, but the switch itself is
done by the clients. The ordering keeps the display valid even when the service
is late.

1. **Arm (service):** unhide the incoming client's `CALayerHost` (its content is
   still hidden, so nothing visible changes), then signal "show *k*".
2. **Show (incoming client):** show its container, wait until one of its frames
   has been presented, then signal "shown *k*".
3. **Hide (outgoing client):** on "shown *k*", hide its container, then signal
   "hidden *k*".
4. **Tidy (service):** on "hidden *k*", hide the outgoing `CALayerHost`, unless
   a newer switch has re-armed it.

The incoming client never shows before the arm is committed. The outgoing client
never hides before the incoming frame is on screen. A late service therefore
delays a switch or the tidy, but can never blank the display. Measured: switches
are one refresh period, the client steps take 30–40 ms, and the arm and tidy are
0.1 ms when the service can run.

**Signalling.** The probe used sockets. In Monado, the signals go through the
shared memory the service already maps read-write into every client
(`struct ipc_shared_memory`, `ipc_client_connection.c`). A new block holds
atomic generation counters:

```c
struct ipc_display_handoff
{
	_Atomic uint64_t arm_generation;   // written by the service
	_Atomic uint32_t incoming_client;  // written by the service with arm
	_Atomic uint64_t shown_generation; // written by the incoming client
	_Atomic uint64_t hidden_generation;// written by the outgoing client
};
```

Each client's presenter checks the block once per vblank, so no extra thread or
wakeup is needed and reactions land within a frame. The service checks
`hidden_generation` from its main loop to tidy; lateness there only costs
latency (two hosted layers unhidden for longer).

**New IPC calls** (`proto/50-compositor.json`):

- `compositor_hosted_attach(context_id)`: the client registers its `CAContext`;
  the service creates the `CALayerHost` (hidden).
- `compositor_hosted_detach()`: on session end; the service removes the host.

Focus policy itself (which client is shown) is unchanged: it is the existing
multi-client active/focused logic, which now drives an arm instead of a layer
merge.

### 5. Tracking without round trips

`ipc_client_xdev_get_tracked_pose()` is a synchronous IPC call
(`ipc_call_device_get_tracked_pose`). With compositing in the client, both the
compositor's timewarp and the app's `xrLocateViews` would wait on a throttled
service thread every frame. Unix-socket IPC gives no priority inheritance, and
Mach turnstile boosts are clamped for externally backgrounded tasks, so the wait
can be long. Moving the compositor alone is not enough.

The service instead publishes tracking into shared memory, and the client
predicts locally:

- The PS VR2 driver writes each fused SLAM pose and the IMU samples since then
  into a lock-free ring in shared memory (sequence counter, device timestamps).
- The client runs the same prediction the driver runs today (SLAM pose
  integrated forward through the IMU samples, then extrapolated) over that ring.
  `get_tracked_pose` for the HMD becomes a local read.
- Other devices keep the IPC path initially.

**The driver's clock mapping hides delivery delay.** The VTS-to-host offset
(`hw2mono_vts`) comes from `m_clock_offset_a2b()`, an exponential filter over
receipt times with a time constant of about 80 ms. A sustained delivery delay is
absorbed into the offset within a fraction of a second. The driver then treats
late samples as fresher than they are, and the delay becomes pose lag. It also
disappears from the trace's "mapped" columns. A shared-memory ring should carry
raw device timestamps, and the client should map them with an estimator anchored
on the fastest deliveries, such as a lower envelope, not a mean.

**Open risk: the driver threads are throttled too.** USB completion and the SLAM
and IMU reader threads run in the service at priority 4 under Game Mode. Device
timestamps keep prediction correct, but samples may reach shared memory late,
which lengthens the prediction horizon. This needs measuring first (see phase 1).
If it is bad, the options are:

- run the PS VR2 USB reader inside the focused client, as GAV's player does
  (one process owns the headset at a time, and the service hands it over on
  focus change);
- or read USB in a small helper process spawned by the client, so it inherits
  the game's coalition.

### 6. Pacing and latency

- **One render per vblank for the newest target.** Monado's presenter already
  keeps a single pending present job, so it does not have the probe's
  counting-semaphore burst. Keep it that way in the hosted target.
- **Latency guard.** GAV's player drops one frame when presents have been two
  or more periods late for a sustained time. The probe showed the same
  start-up offset (24 ms instead of 16 ms until the first reset). Add the guard
  behind an option, and decide its default from Monado's own timing traces over
  long sessions.

### 7. What moves where

| Area | Plan |
| --- | --- |
| Projection, quad and other layers of the focused client | Client |
| Distortion, timewarp, depth reprojection | Client (same `comp_main` code) |
| Foveation (`XR_FB_foveation`, runtime-owned gaze) | Client; gaze from the device over IPC, not per frame |
| Passthrough (`XR_FB_passthrough`) | Stays on the service path at first: the camera frames live in the service. Later, share them as IOSurfaces. |
| Launcher/home and service-rendered content | Service, through its own layer |
| Overlay clients over a game | Phase 3 (below) |
| Refresh-rate switching | Service (owns the display mode); clients request it over the existing IPC |
| Wine clients | Service path at first; hosting needs a `CAContext` inside the Wine process, to be verified |
| Chromium WebXR | Service path at first; its GPU process already creates `CAContext`s, so likely feasible later |

### 8. Fallbacks

- **Private API missing.** Check it as Chromium's `RemoteLayerAPISupported()`
  does (class and selector checks). If it fails, use today's service-composited
  path and log once.
- **Kill switch.** `XRT_MACOS_CLIENT_COMPOSITOR=0` forces the service path.
- **Client crash.** Its `CAContext` disappears and its host layer shows nothing.
  The service sees the IPC disconnect and shows its own layer. The game has gone,
  so Game Mode ends and the service is no longer throttled. Still worth
  measuring the gap, and whether an opaque client layer stacked over a visible
  service layer keeps direct scanout. If it does, the service layer can stay
  underneath permanently as an instant fallback.

### 9. Output copy into the drawable (known cost, 2026-10-13)

Client swapchain images are zero-copy into the compositor: native Metal
swapchains are imported straight into Vulkan, and the compositor samples them
in place. The compositor's **output** is not. `comp_main` writes each frame
into one of three IOSurface-backed target images owned by the presenter
(`metal_images` / `io_surfaces` in `comp_window_macos.m`). The presenter core
then waits for `render_complete` on its Metal queue, and blits the whole target
into the `CAMetalDrawable` before `presentDrawable`
([comp_window_macos.m](../src/xrt/compositor/main/comp_window_macos.m),
`copyFromTexture:cwm->metal_images[index]`). The service's window target and
the hosted target share this step.

**Measured cost.** In the 2026-10-12 Chromium Instruments trace, the
4000×2040 blit takes 0.88–1.35 ms GPU per frame (p50; p95 1.6–2.0 ms):
11–16% of the 8.34 ms frame budget at 120 Hz. It also moves about 4 GB/s
through memory. For comparison, compositor compute (`vkCmdDispatch`) takes
2.3–3.3 ms per frame (p50), depending on the client's layers. See
[the display-phase record](macos-psvr2-timing-diagnostics.md#built-in-display-refresh-phase-and-chromium-frame-rate-drops--2026-10-12)
for the trace.

**Why it exists.** No decision record was found; these reasons are inferred
from the design:

- Rendering straight into a drawable requires holding that drawable before
  rendering. The evidence ledger rules in compositor-thread `nextDrawable`
  waits as a cadence-loss mechanism. The off-thread present worker and drawable
  slot exist to keep drawable acquisition away from the compositor.
- A rendered target is not tied to a drawable. The newest-frame worker can
  therefore supersede a pending frame without spending a drawable.
- With passthrough active, the presenter composites the camera image and the
  layers into the drawable in Metal, so that path needs a Metal step anyway.

**Possible removal.** The drawable slot now prefetches the next drawable about
a frame ahead. Core Animation cycles a small fixed set of drawable surfaces:
three IOSurfaces in the trace. The compositor could import those once into
Vulkan, and render into the prefetched drawable's surface. Costs:

- the compositor must wait, or skip, when no drawable is ready. During the
  periodic WindowServer bursts, that is back-pressure on the renderer instead of
  a superseded present;
- newest-frame substitution changes form;
- passthrough still needs its Metal composition.

**Status, 2026-10-13.** Offscreen direct output reduces GPU work, but physical
prefetch acquisition and callback-supplied drawable trials lose cadence to CA
copying. Non-opaque driven layers improve loaded throughput by gaining another
refresh of buffering, not by demonstrating earlier display. The unsuccessful
implementations and diagnostic probes are removed. Keep copying and submission
backpressure; see the [measured rejections](macos-compositor-gpu-efficiency.md#rejected-experiments).

## Clean-up once this works

- Done 2026-09-30: the XPC importance lease (`XRT_MACOS_XPC_IMPORTANCE`), the
  captured XPC context adoption (`os_macos_xpc_context_*`) and the `Adaptive`
  `ProcessType` default are removed; the LaunchAgent is `Interactive` again.
  They addressed a cause (adaptive-daemon background) that Game Mode does not
  use.
- The process-activity diagnostic is already gone. The direct service hosts the native Metal XPC registry. External
  compatibility tracing and launch tooling live in `macos-wine-xr`.

## Phases

**Phase 1: measure the tracking path under Game Mode.**
Record the service's PS VR2 traces (`PSVR2_TIMING_TRACE=1`) while Unreal runs
windowed, then fullscreen with Game Mode, then windowed again. Analyse them with
`scripts/psvr2_delivery_delay.py`. See [Running phase 1](#running-phase-1).
*Decides:* whether tracking can stay in the service (shared-memory ring) or must
move into the client.

**Phase 2: single focused client, hosted.**
Presenter split, hosted target, in-process compositor for the focused client,
`compositor_hosted_attach`. Poses stay on IPC (phase 1 showed tracking delivery
is unaffected); the shared-memory pose ring moves to phase 4. The service shows the
client's host layer when the session becomes visible and hides it at session
end, with no mid-session handoff yet.
*Accept:* with Unreal and Game Mode, the client compositor thread stays at 97,
presents keep the unloaded baseline (about 0.5 % long intervals, 16 ms latency),
and there is no regression without Game Mode.

**Phase 3: handoff.**
The shared-memory handoff block, arm and tidy in the service, show and hide in
the client presenter. Handoff between the launcher (service layer) and a game,
and between two hosted clients.
*Accept:* one-period switches, no blank frames, and a throttled service only
delays the start of a switch.

**Phase 4: overlays and the rest.**
Two options for overlay clients over a game:

- the focused client composites the overlay's layers, read from shared memory
  and IOSurfaces, which is today's multi-client merge moved into the client;
- or each client composites its own distorted layer with alpha, and
  WindowServer blends the stacked host layers. That is simpler, but the probe
  measured about one extra frame of latency with two visible host layers.

Then passthrough frame sharing, Wine and Chromium.

## Risks and open questions

- **Tracking under throttling** (phase 1). This is the largest unknown.
- **Private API stability.** `CAContext`/`CALayerHost` have no documentation or
  compatibility promise; Chromium and WebKit depend on them. Mitigated by the
  runtime check, the kill switch and the fallback path.
- **GPU contention.** The client compositor's Vulkan work now shares the game's
  GPU queue priority, rather than the service's. That is probably better under
  Game Mode, but needs measuring with a heavy game.
- **Output copy.** Every presented frame is blitted from the compositor's
  target into the drawable: about 0.9–1.35 ms GPU at 4000×2040. See
  [component 9](#9-output-copy-into-the-drawable-known-cost-2026-10-13).
- **Per-process cost.** Every OpenXR client carries a compositor: memory,
  shader compile at session start, and MoltenVK start-up.
- **Composition-mode hitches at handoff.** The hybrid method showed one
  repeated frame around some switches. That is acceptable for focus changes,
  but worth checking with the real presenter.

## Running phase 1

**What is measured.** `received_ns` is the host clock read in the driver's
libusb transfer callback, that is, when the service's reader thread handled the
data. Throttling delays exactly that. `scripts/psvr2_delivery_delay.py` compares
receipt time with device time (VTS) against the lower envelope of their
difference over a rolling window. That cancels the fixed offset and slow clock
drift, so reader-thread delay shows in full. It reports, for IMU and SLAM:

- delivery delay percentiles, overall and per 10 s bucket;
- arrival gaps (IMU normally 1 ms, SLAM 16.7 ms);
- for IMU, the delay absorbed into the driver's own mapping, which is the pose
  lag the current driver adds.

The envelope needs some prompt deliveries inside each window, so also run with a
window covering the whole session (`--window-s 120`). The windowed-only control
run shows how much clock drift that long window lets through.

**Setup.** Build this branch. Make sure no other `monado-service` is loaded
(persistent install: `monado-service-xpc-control uninstall`), then register a
development service that picks up the trace variables:

```sh
export PSVR2_TIMING_TRACE=1
export PSVR2_DRIVER_TIMING_TRACE=1   # the IMU/SLAM/pose files need both
export PSVR2_TIMING_TRACE_DIR="$HOME/psvr2-trace"
mkdir -p "$PSVR2_TIMING_TRACE_DIR"
build/src/xrt/targets/service/monado-service-xpc-control bootstrap
```

The service starts on the first client connection. Each service process writes
its own `monado_psvr2_<PID>_*.csv`. Check that `_imu.csv` and `_slam.csv`
appear once the headset is tracking. `bootstrap` copies every `PSVR2_*`
variable from the shell, so a `PSVR2_DRIVER_TIMING_TRACE=0` left over from
another setup silently disables them.

**Run A: control, no Game Mode.** Start the Unreal app windowed on the Mac
display. Wear the headset and move your head naturally for about 100 s. Quit the
app, then `monado-service-xpc-control bootout` so the service exits and flushes
its traces.

**Run B: Game Mode.** `monado-service-xpc-control bootstrap` again, then start
the same Unreal app windowed. Switching to Terminal ends Game Mode, so start a
background policy log *before* going fullscreen:

```sh
P=build/src/xrt/targets/macos_layer_host_probe
SVC=$(pgrep -x monado-service); GAME=<Unreal app pid>
sudo -v   # cache credentials so the loop can read the Game Mode flag
while true; do
  for pid in $SVC $GAME; do
    printf '%s ' "$(date +%T)"; sudo -n $P/macos-layer-host-probe --role query --pid $pid
  done
  sleep 2
done > ~/psvr2-trace/policy.log 2>&1 &
```

Then, without returning to Terminal, go fullscreen and toggle Game Mode from
its menu (the menu-bar item), rather than by changing the window:

1. About 20 s with Game Mode off.
2. Game Mode on for about 15 s, then off for about 15 s; repeat two or three
   times. Keep moving your head throughout. Short periods get data before
   Unreal's swapchain-wait abort, which hit about 21 s into Game Mode.
3. Quit the app (or let it abort), then stop the loop (`kill %1`) and
   `bootout`. The service keeps running after an app abort, so `bootout` still
   flushes its traces.

`policy.log` should show the service switching to `ext_darwinbg=1` and the
game to `game_mode=on` for the fullscreen minute, with wall-clock times that
also mark the switches. The `sudo` credential cache normally lasts 5 minutes,
which is enough for the run.

**Analysis.**

```sh
scripts/psvr2_delivery_delay.py --window-s 30 \
    ~/psvr2-trace/monado_psvr2_<PID_A> ~/psvr2-trace/monado_psvr2_<PID_B>
scripts/psvr2_delivery_delay.py --window-s 120 --bucket-s 0 \
    ~/psvr2-trace/monado_psvr2_<PID_A> ~/psvr2-trace/monado_psvr2_<PID_B>
```

**Reading it.**

- Run A sets the noise floor: IMU delivery delay p99 should be a few ms, with
  few gaps over 5 ms.
- In run B, compare the Game Mode buckets with the windowed ones either side.
- If Game Mode adds no more than a few ms at p99 (tens of ms max), tracking can
  stay in the service with a shared-memory ring.
- If p95 rises into tens of ms, or gaps reach hundreds of ms, the reader thread
  is being starved. USB reading then has to move into the focused client or a
  helper process in its coalition.
- The "absorbed into mapping" figure during Game Mode is the extra pose lag the
  current driver already adds today.
- The `query` output should show `ext_darwinbg=1` on the real service, matching
  the probe's host.

## Phase 1 result (2026-09-29)

One Unreal session of about 97 s with Game Mode toggled from its menu. Service
pid 19721, `--window-s 30`. The throttled spans come from `compositor_rt.csv`
(compositor thread at priority 4): 8.0–10.4, 25.2–37.7, 46.3–57.8 and
63.9–74.4 s, about 37 s in all.

| | Not throttled | Throttled by Game Mode |
| --- | --- | --- |
| IMU delivery delay, median / p95 / p99 / max | 1.37 / 1.67 / 2.12 / 17.7 ms (n=80 231) | 1.43 / 1.69 / 2.15 / 76.7 ms (n=73 691) |
| SLAM delivery delay, median / p95 / p99 / max | 4.16 / 8.59 / 10.3 / 18.2 ms (n=2 416) | 3.97 / 8.39 / 9.31 / 61.1 ms (n=2 216) |

Whole session: IMU delay absorbed into the driver's mapping, median 1.43 ms,
p99 2.75 ms, max 23.7 ms; 9 IMU arrival gaps over 5 ms; 6 SLAM gaps over 30 ms.

- **Typical delivery is unaffected.** Median, p95 and p99 are the same with and
  without Game Mode, to within about 0.1 ms. The PS VR2 reader's work per
  wake-up is tiny, and it still gets CPU time promptly at priority 4 under a
  real game's load.
- **Game Mode adds rare spikes.** The worst delays (77 ms IMU, 61 ms SLAM,
  against 18 ms otherwise) and the few long gaps fall in throttled periods.
  The driver's 80 ms clock filter turns such a spike into a short pose-lag
  excursion (up to 24 ms in this session).
- **Decision: tracking stays in the service.** No USB reader moves into the
  client or a helper. Phase 2 is essentially moving the compositor.
- **The shared-memory pose ring moves to a later phase.** It is still worth
  having: mapped with a lower-envelope estimator, it would ignore late samples
  instead of absorbing them, removing the pose-lag excursions, and it removes
  IPC from pose queries. But phase 2 does not depend on it.

The throttled share of compositor samples (12.7 %) is much lower than the
throttled share of time (about 38 %), because a starved compositor takes few
samples; the time spans are the right measure.

The 120 s window is not useful. Its per-bucket p95 creeps from 1.2 to 3.1 ms
over the session, the signature of about 20 ppm drift between the headset
clock and the host clock, which a 30 s window keeps under about 0.6 ms.

## Phase 2 status (2026-09-29)

All of phase 2 is in the tree, behind `XRT_MACOS_CLIENT_COMPOSITOR=1` in the
client's environment. Without it, clients take exactly the old service path.

- **Service side** (`ipc_server_macos_display_host.c`, `comp_macos_frontend.m`):
  a table of client `CALayerHost`s above the presenter's own layer, with
  `compositor_hosted_attach`, `_set_visibility` and `_detach`. The layer is
  removed when the client disconnects.
- **Hosted frontend** (`comp_macos_frontend.m`): in a client, the
  `CAMetalLayer` sits in a `CAContext` rather than in a window. It shows
  itself in the handoff order (shown, then exclusive after the first present).
- **Metal swapchains** (`comp_metal_glue.c`): service builds carry both paths
  and select from the native compositor's `is_remote` property: a local
  compositor uses direct swapchains and a local semaphore pair. Service
  semaphore creation receives its compositor and Metal device explicitly. The
  non-blocking release (wait thread) is the default in both, as in the
  service path; `XRT_MACOS_APP_RELEASE_SHARED_EVENT_WAIT_THREAD=0` turns it
  off.
- **IPC client** (`ipc_client_macos_hosted.c`, `ipc_client_system.c`): when
  asked, the client creates an owned hosted connection binding and an explicit
  target factory, then calls `comp_main_create_system_compositor()` on the IPC
  head device. The binding is passed to the frontend and the session adapter.
  Sessions are headless on the service side. The local compositor's events replace the
  compositor events of the service's unused per-session compositor. If the
  local compositor cannot be created, the binding and factory are released and the
  client falls back to the service.
- **IPC head device**: the shared memory now carries the screen size, frame
  interval, viewports, rotations and distortion FoVs. A hosted client builds
  its distortion mesh once at start-up by copying the mesh the service
  device already has, in one `device_get_distortion_mesh` call. If that
  fails, or with `XRT_IPC_DISTORTION_MESH_TRANSFER=0`, it computes the mesh
  through the service's device instead: one IPC round trip per vertex, about
  8,500 at the default `XRT_MESH_SIZE`. In Unreal on the M5 the copy took
  0.6 ms and the per-vertex path 217 ms with the service unthrottled; the
  per-vertex path would be far slower if Game Mode throttled the service as
  the game starts.
- **Distortion elsewhere** (`device_get_distortion_grid`): the compositor also
  samples the distortion per texel, for the compute path's 128 x 128
  distortion images and the 512 x 512 passthrough maps. A hosted client
  fetches the service device's distortion on a 513 x 513 grid per view in one
  call per view (about 12 MB, 18 ms in a Linux test) and interpolates it
  locally. Offline, against the PS VR2 distortion function: 0.5 px worst,
  0.013 px mean, in a 2800-pixel eye buffer. For scale, the service's own
  compute path, which interpolates a 128 x 128 image, is up to 6.3 px off
  the exact function at the edge. `XRT_IPC_DISTORTION_GRID_POINTS` sets the
  size; 0 falls back to one call per point. The PS VR2 driver builds its mesh at start-up, so the service
  always has one to send. `IPC_LOG=info` logs which path was used and how
  long it took.

- **Passthrough** (`u_frame_share`, `device_passthrough_share_get`): the
  cameras belong to the service's driver, which has one pair of sinks, owned
  by the service's compositor. That compositor's sink also publishes each
  BC4 camera frame into a shared-memory frame share (three slots per eye,
  sequence-checked, no locks between processes), created when a client first
  asks. The producer retains a writable mapping, while the descriptor sent
  to consumers is opened read-only and mapped with `PROT_READ`. Consumers
  cannot use that descriptor to mutate the frame-share layout, truncate the
  object, or create a writable shared mapping. The shared memory's
  `passthrough_share_available` says whether the service has an attached camera
  source. The IPC head device gains `set_passthrough_sinks` at device creation,
  so OpenXR reports the capability before session creation for both service and
  hosted compositing (corrected 2026-10-08). When a hosted compositor attaches sinks, it maps the share and a thread pushes new frames
  into the client compositor's sinks, polling every 2 ms, so the existing
  Metal passthrough code runs unchanged. The UV maps come from the
  distortion grid above. Requires `PSVR2_CAMERA_STREAMS=1` for the service,
  as before. The user confirmed calibrated camera background plus virtual scene
  with the native diagnostic on 2026-10-08; see the
  [hardware record](macos-psvr2-passthrough-calibration.md#calibrated-hosted-blended-scene-visually-confirmed-2026-10-08).

The shared-memory layout changed, so rebuild native IPC clients alongside
the service. The external compatibility proxy must use the matching Monado
headers; its Wine-facing ABI is maintained in `macos-wine-xr`.

- **Session and focus** (`compositor_hosted_session_active`): a hosted
  client never waits for frames in the service, which is what normally marks
  a session active there. Its local `begin_session`/`end_session` (and
  session destroy) now report the session active or inactive instead, so the
  service's usual focus logic covers hosted clients: the newest active
  application is visible and focused, and falls back to the previous one when
  it ends. The service's per-client compositor turns those decisions into
  state-change events on the client's service-side session; the client
  applies them to its local compositor (which tells the application) and to
  its hosted layer.
- **Handoff (phase 3)**: a hosted client's layer is now shown only when the
  service makes its session visible, not when its compositor starts. Being
  shown raises its host layer above any other, then it goes exclusive after
  its first frame, and the application losing focus hides its own layer. The
  service's own layer reappears when no hosted layer is exclusive. So
  launching a second application covers the first only once it has begun
  its session and drawn a frame, and ending it brings the first back.
  `XRT_MACOS_HOSTED_FOLLOW_SERVICE_FOCUS=0` restores the earlier behaviour
  (show when the session begins, ignore the service's focus). Not yet run on
  hardware.

### Ownership and teardown hardening (2026-10-01)

`comp_macos_frontend.m` owns the window or CAContext, the Metal layer and the
service's hosted-layer table. Both frontends share display validation and
Metal-layer construction. Rendering, pacing and drawable presentation remain
in the single `comp_window_macos.m` implementation.

The client binding (`u_macos_hosted_client`) is reference-counted and owned by
the IPC instance. There is no process-wide hosted-client registry. The local
session uses a compositor-scoped lifecycle observer in `comp_multi`, so it
does not replace compositor entry points or look up a process-global session.
Duplicate local sessions are rejected before a new remote session is created.

End and destroy hide the hosted layer synchronously before reporting the
session inactive. The server also hides on deactivation and session teardown,
and rejects show/exclusive requests from inactive sessions. This restores the
service's layer even if the application never polls another event. A submitted
drawable captures a handoff generation; callbacks from before hide, detach or
close cannot promote a later handoff. Callback objects retain the binding,
and closing the binding disarms its IPC callbacks before the connection dies.

Linux regression tests cover descriptor rights and publication, end and
destroy without event polling, independent instances, duplicate-session
rejection, failed activity reports, and stale presentation callbacks. The
Objective-C frontend changes still need a macOS build and on-headset checks:
end/destroy while exclusive, begin/end/begin, switching between two apps,
service fallback, and passthrough with `PSVR2_CAMERA_STREAMS=1`.

Not done yet:

- Hosted clients that are not visible keep compositing and presenting into
  their hidden layer. Pausing the presenter while hidden would save GPU time.
- Overlay sessions (phase 4) are not handled specially.

### First hardware run (2026-09-30)

`psvr2-openxr-test` on an M5 with the PS VR2 at 120 Hz, at `da3a939`, with
and without `XRT_IPC_DISTORTION_MESH_TRANSFER=1`. Both looked correct in the
headset. The client composited in-process through the hosted front-end, and
the compositor thread's time constraint was set in the client. Present
completion averaged about 8.5 ms, with 4 to 9 late frames per 240. The IPC
connection error at start-up comes from the service being launched by
launchd, not from this path.

Still to do: a baseline of the same build without
`XRT_MACOS_CLIENT_COMPOSITOR`, and the Game Mode run that phase 2 is for.

### Unreal (2026-09-30)

The first Unreal runs fell back to the service's compositor. The in-process
compositor failed because it started SDL video for the peek window's Vulkan
extensions even with no peek window requested, and Unreal creates the
compositor on its game thread, where SDL video cannot start (`ffe7d26`). The
first run also crashed in teardown on uninitialised Vulkan queue mutexes
instead of falling back (`fe144b2`). Mesh start-up: 217 ms per-vertex, 0.6 ms
copied, which made the copy the default.

### Unreal under load, Game Mode on and off (2026-09-30)

A heavy scene (5600x2856 swapchain, Lumen on) with the in-process
compositor, switching Game Mode on and off from the Cmd-Esc menu:

- The compositor held 120 Hz: 3,129 frames in 28 s, frame interval median
  8.34 ms, p99 8.66 ms, eight intervals over 12 ms (worst 52 ms, once).
  Present completion had 0 to 6 late per 240. No change with Game Mode.
- The compositor thread never woke late, and pose queries over IPC took
  0.09 ms median, 0.4 ms worst, throughout. No sign of the service being
  throttled on the pose path. (No policy log was taken for this run.)
- Unreal ran at about 13 fps in all three configurations: in-process with a
  blocking release (13.4 fps, finish-rendering 69 ms), in-process with
  `XRT_MACOS_APP_RELEASE_SHARED_EVENT_WAIT_THREAD=1` (13.6 fps, 33 ms), and
  through the service's compositor (13.0 fps, 10 ms). The scene is GPU-bound;
  the blocking release only moves where Unreal waits. The visible judder is
  the compositor reprojecting each game frame about nine times.
- No swapchain wait timeout under Game Mode, unlike the phase 1 Unreal run.
- Traces, in-process blocking release (run 4, Game Mode toggled) against the
  wait thread (run 5): compositor interval p99 8.63 and 8.60 ms; wake
  lateness 0; pose query median 0.09 ms; 13.5 and 13.7 new app frames/s;
  layer age at display median 33 ms in both. In run 5 the client's
  compositor thread kept its time constraint at priority 97, task maximum
  priority 63, in all 4,287 samples. The wait thread is now the default.

### Phase 2 result: A/B under Game Mode (2026-09-30)

Game Mode was toggled from the Cmd-Esc menu in all three Unreal runs. The
service's compositor RT trace shows when it was throttled:

| | Service compositor (run 6) | In-process compositor (runs 4, 5) |
| --- | --- | --- |
| Thread policy, Game Mode on | timeshare, priority 4, task max 4 | time constraint, priority 97, task max 63 |
| Frames/s, Game Mode on | 13.5 and 17.7 (two spans) | 120 |
| Interval p50 / p99, Game Mode on | 62 / 107 ms, max 108 ms | 8.34 / 8.6 ms |
| Frames/s, Game Mode off | 120 | 120 |
| Interval p50 / p99, Game Mode off | 8.34 / 8.54 ms | 8.34 / 8.6 ms |

The service was throttled in the in-process runs too (its idle compositor
thread sampled at priority 4, task max 4), yet the client's compositor
thread kept its time constraint and pose queries over IPC stayed at 0.09 ms
median. Moving the compositor into the game's process removes the Game Mode
demotion from the display path, which was the aim of phase 2.

### Testing phase 2

1. Start the service as usual. Its presenter must own the headset window.
2. Run the application with `XRT_MACOS_CLIENT_COMPOSITOR=1`, for example
   `XRT_MACOS_CLIENT_COMPOSITOR=1 hello_xr -g Metal`. For a bundled game, set
   the variable in the launch environment.
   Add `IPC_LOG=info` to log how the distortion mesh was built and how long
   it took.
3. The client log should say `Compositing in-process; the service hosts this
   client's layer`. The service log should show the attach and the visibility
   changes. `U_LOG_W` "In-process compositor unavailable" means it fell back.
4. Repeat the phase 1 Unreal run with `PSVR2_TIMING_TRACE=1`, with and without
   Game Mode. The compositor RT trace now comes from the client process.

### UE display-link follow-up (2026-10-03)

The four user-run MonadoMacTest sessions reproduce service priority-4
throttling (17–18 Hz physical presentation) and recovery at priority 97
(about 119 Hz). The hosted CA/CV pair completes presentation work at about
113/109 Hz, but UE submits only 7.62/7.44 new frames/s and reports 90/195
shared-event waits over 100 ms. The user confirms the app normally runs at 13–14 FPS and intentionally
stresses compositor behaviour with a heavy client. Slow updates and event
waits do not by themselves establish a regression; these captures measure
compositor resilience under load rather than healthy 120 FPS app rendering. The client selector did not change the display link in the
two service-compositor runs: both used CV. Hosted physical presentation and
RT CSVs are empty, so do not infer scanout rate or priority from command
completion. See [the run mapping and limitations](macos-psvr2-timing-diagnostics.md#unreal-game-mode-follow-up--2026-10-03).

The user confirms Game Mode was active in all these runs, with the Cmd+Esc
menu temporarily suspending it during the middle third. A subsequent CA
service run (PID 48751) reproduces 17.7 Hz during active Game Mode and
119.03 Hz during the menu interval; its physical presentation traces flushed
successfully with buffering unchanged. Changing CV to CA cannot avoid the
service's external scheduler demotion.

### Fully buffered UE stress repeats (2026-10-03)

Normal Cmd+Q shutdown now demonstrated usable fully buffered hosted physical
presentation and RT traces. In matched 40-second heavy-client windows, CA/CV
physically present at 105.18/100.08 Hz, with 13.86/19.49% intervals over 12 ms,
while each app submits 6.61 new frames/s. Both hosted compositor threads remain
priority 97 throughout; the service is externally backgrounded. Direct Game
Mode flag verification was unavailable. An attempted fullscreen transition
crashed UE during swapchain format/render-target recreation, so successful
repeats retained startup window state without a menu interval. See
[the physical evidence and limitations](macos-psvr2-timing-diagnostics.md#fully-buffered-hosted-unreal-repeats--2026-10-03).


## Remaining tracking dependency — 2026-10-03

Client-hosted compositing remains the Game Mode architecture. A separate UE
policy diagnostic (game PID 9801, service PID 9959) shows the service externally
backgrounded with every sampled thread at priority 4 while UE's compositor
threads remain priority 97. Rendering in UE avoids service render throttling;
synchronous view-pose IPC still reaches the throttled service and shares the
app's transaction connection. Some measured renderer stalls coincide with long
pose retrieval, but the current timing stages do not separate connection
contention from service/client scheduling for each stall.

Active shared-event wait-thread readiness is verified by client GPU trace
semaphore pushes, waits and ready/scheduled events, plus presenter shared-event
handoff logs. It gates new source-frame readiness without blocking each headset
refresh. It does not remove the tracking IPC dependency.

The compositor-on-CA-thread experiment, including a deferred run-loop revision,
was removed after repeated comparisons showed no physical timing benefit.
Retain ordinary CA pacing and client-hosted rendering. The next experiment
is a timestamped shared tracking snapshot/stream published at driver ingestion,
with equivalent client-local prediction. Validate freshness, validity, sequence
consistency and moving-head physical pose timing before making it a default.
It is implemented opt-in below; a shared snapshot cannot fix
stale service-side production by itself. See the
[experiment and policy evidence](macos-psvr2-timing-diagnostics.md#deferred-run-loop-results-and-retirement).

## Shared PS VR2 tracking experiment — 2026-10-03

Branch `codex/macos-shared-tracking`, based on `2276cfba9` with the existing
uncommitted CA pacing/diagnostic changes preserved. Opt in on the **client** with
`XRT_MACOS_SHARED_TRACKING=1` alongside `XRT_MACOS_CLIENT_COMPOSITOR=1`.
Use matching newly built client and service binaries. This experiment replaces
future head/view-pose queries from the hosted compositor with local prediction;
it does not move USB ownership or the service's general space graph into UE.
Application `locate_space`, `locate_spaces`, and `locate_device` operations through
the IPC space overseer still use the service.

The driver publishes a pointer-free snapshot under its existing `data_lock`
after each status/IMU USB batch, SLAM update, and first-pose recenter query.
The snapshot includes the latest raw SLAM relation, gyro samples back through
that SLAM timestamp (up to the existing 1024-sample FIFO capacity), latest gyro,
VTS-to-host clock offset, acceleration and continuity predictor state/parameters,
tracker-to-head and recenter transforms, and current IPD. The consumer rebuilds the needed gyro window in an existing local FIFO allocation
for each new coherent snapshot, preserving distinct equal-timestamp samples,
and uses the **same extracted
future-pose helper** as the driver. Full SLAM-to-target position prediction,
optional acceleration/continuity, angular-velocity seeding, tracker-to-head lever
arm velocity, and recenter rotation are preserved.

A new appended macOS IPC command negotiates version and exact mapping size;
the established per-client IPC shared-memory layout is unchanged. The producer
mapping is writable only in the service, and clients receive a read-only
file descriptor/mapping. Publication and reads use atomic 64-bit payload words
and a sequence check, rather than non-atomic seqlock memcpy. Readers make at most
three attempts and retain their last coherent state on contention. A local
mutex protects each HMD's cache/FIFO across application and compositor callers.
The service detaches the driver producer under `data_lock` before unmapping it
when the last reader disconnects, including abnormal IPC disconnects. Publication
is inactive in the ordinary IPC baseline.

Calibration startup, initial recenter initialization, historical targets at or
before the latest SLAM sample, unsupported devices, and other inputs retain
service queries. Future queries from a coherent snapshot keep the existing
500 ms SLAM staleness rule: preserve VALID, clear TRACKED and velocity validity,
zero velocities, and freeze the raw pose. This is the driver's existing rule;
it does **not** impose a new freshness guarantee for IMU samples. The shared
transport cannot repair stalled USB production or a stale source clock mapping.

`PSVR2_TIMING_TRACE=1` adds `shared_tracking.csv`, respecting
`PSVR2_TIMING_TRACE_FULLY_BUFFERED=1`. Each query records query/target/end host
times, snapshot sequence, producer publication time, mapped SLAM and IMU times,
gyro count, resulting flags, RPC fallback, and snapshot-read miss. Source ages
must be inspected alongside compositor pose-query and physical presentation
traces. The initial static-headset pilot had no measured-window RPC fallbacks,
pose-query p99 0.016 ms, mapped IMU-age p99 1.53 ms and maximum 75.93 ms; this
establishes transport operation, not moving-head smoothness.

Validation: full `build-wine` build and all 36 macOS CTests passed, including
concurrent snapshot coherence/bounded read failure, future gyro prediction
against the full FIFO across targets before/after the latest IMU, host-domain
staleness, tracker-to-head/recenter velocity behavior, and acceleration/continuity
state transfer. Linux CI and moving-head visual validation remain pending.

Five alternating static UE captures per path confirm median run pose-query p99
0.185→0.016 ms and worst query 31.197→0.132 ms. Physical means favour local
tracking while medians favour IPC, so there is no demonstrated smoothness gain.
The final FIFO importer was tightened after those repeats to preserve distinct
equal-timestamp samples; its verification is separate. See the
[comparison and source-age evidence](macos-psvr2-timing-diagnostics.md#shared-tracking-and-client-local-prediction--2026-10-03).

The final allocation-free importer also passes all 36 macOS CTests and a separate
static headset capture (UE 27689): 10,488 local queries, no RPC fallback,
IMU-age p99 1.289 ms / max 12.605 ms, and physical presentation 117.35 Hz.
Keep the path opt-in; moving-head validation is the next hardware gate.

### Moving-head gate prepared

The shared snapshot is now version 2 and carries actual IMU callback receipt,
reconstructed sample time and SLAM receipt. Client traces include raw device
clock values and the returned pose, allowing source delivery and prediction to
be joined to physical presentation without treating mapped ages as ground truth.
The capture runner verifies required traces stay buffered, closes UE and the
service normally after measurement, then restores the original registration.
A static preflight verified all 1,204 physical frames join to exact pose targets;
the user will run the moving-head/Game Mode transition later. See the
[protocol, buffering correction and evidence](macos-psvr2-timing-diagnostics.md#prepared-moving-head-freshness-capture--2026-10-03).

Longer term, extend the transport to coherent device/input state and evaluate
spaces/prediction in the client. Controller/hand/space calls still use service
IPC today. Shared memory only removes query blocking; it cannot make delayed
sensor acquisition timely. The moving-head receipt/device-clock evidence is the
gate for deciding whether acquisition itself needs a client process or a helper
whose scheduling remains adequate under Game Mode.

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

The recovered second moving capture retains fast shared queries (p99 0.012 ms,
no RPC fallbacks) and 117.59 Hz physical output, but the user reports persisting
movement jumpiness. Completed-frame stalls are reproduced independently of
sensor gaps in some events; uncorrected translation at low-rate UE source
refreshes remains a separate candidate. Keep shared tracking opt-in and do not
claim a complete smoothness fix. See the
[second moving capture](macos-psvr2-timing-diagnostics.md#recovered-second-moving-head-capture--2026-10-03).

The workload A/B qualifies the raw-query result: the compute renderer can replace
the queried scanout targets with submitted projection poses. In the low-cost
run, effective source/target orientations are identical for 96.8% of matched
frames even though timewarp is enabled. Shared tracking is functioning, but
query timing/accuracy alone does not establish the pose actually used for drawing.
Correct this macOS selection before judging its visual benefit; see the
[effective timewarp evidence](macos-psvr2-timing-diagnostics.md#ue-workload-ab-results-and-effective-timewarp--2026-10-03).

The macOS target-pose override is now removed from the compute path. A low-cost
UE preflight verifies the renderer uses the exact fresh shared query on all 609
compared physical frames. Full build, 36 macOS CTests and 15 Python diagnostics
pass. Moving-head subjective confirmation remains pending; this does not fix
all acquisition or presentation stalls. See the
[target-pose correction](macos-psvr2-timing-diagnostics.md#fresh-scanout-target-fix--2026-10-03).

The next user moving pair confirms regular judder is gone after the target-pose
fix, while stalls and occasional partly black frames/noise persist. Both
app-release semaphore waits and compositor-output shared-event waits are active.
Inspection finds local Metal swapchains missing the service path's opposite
direction of protection: GPU completion before returning a source image for
application reuse. Direct and ordinary local Metal paths now enable the existing
per-image Vulkan timeline guard. A logging check verifies actual reuse waits;
visual corruption validation remains pending. See the
[handoff evidence and next check](macos-psvr2-timing-diagnostics.md#moving-head-confirmation-and-local-metal-image-reuse--2026-10-03).

The user now confirms the local Metal reuse guard fixes the partial black frames
and black noise. Retain both this guard and fresh target poses. Occasional stalls
remain a separate unresolved issue; no new timing capture is attributed to this
confirmation. See the
[visual result](macos-psvr2-timing-diagnostics.md#user-confirms-image-reuse-correction).

### Output visibility after diagnostic cleanup — 2026-10-03

GPU image-reuse protection remained enabled when black noise recurred after
pixel-readback cleanup. A readback-on comparison logged 453 reuse waits and
453 completions and removed the noise subjectively. The macOS compute output
now retains a full GPU memory barrier before the Metal handoff even with
readbacks off; the user confirmed this fixes the regression. Per-image reuse
protection, output visibility and readiness shared-event ordering serve
different purposes and all remain required. See the
[timing confirmation](macos-psvr2-timing-diagnostics.md#user-confirms-explicit-output-barrier--2026-10-03).
