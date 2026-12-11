// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "util/u_passthrough_calibration.h"
#include "util/u_play_area.h"
#include "xrt/xrt_defines.h"
#include "xrt/xrt_frame.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define U_ROOM_SCAN_LIVE_MAX_TRIANGLES 1536

enum u_room_scan_control_action
{
	U_ROOM_SCAN_STATUS = 0,
	U_ROOM_SCAN_START = 1,
	U_ROOM_SCAN_STOP = 2,
	U_ROOM_SCAN_STAGE_CANDIDATE = 3,
	U_ROOM_SCAN_SETUP_STATUS = 4,
};

struct u_room_scan_triangle
{
	struct xrt_vec3 v[3];
};

struct u_room_scan_live_mesh
{
	struct u_room_scan_triangle triangles[U_ROOM_SCAN_LIVE_MAX_TRIANGLES];
	uint32_t triangle_count;
	bool has_floor_y;
	float floor_y;
	uint32_t keyframes_fused;
	bool candidate_ready;
	struct u_play_area_polygon candidate_polygon;
};

struct u_room_scan_live_status
{
	bool active;
	uint32_t keyframes_fused;
	uint32_t triangle_count;
	bool has_floor_y;
	float floor_y;
	bool candidate_ready;
};

struct u_room_scan_live;

//! Create a background stereo room-mesh scanner from a calibrated stereo pair.
//! Starts enabled if @p start_enabled is true; otherwise stays paused (no worker thread) until enabled.
struct u_room_scan_live *
u_room_scan_live_create(const struct u_passthrough_calibration *cal,
                        uint32_t width,
                        uint32_t height,
                        bool start_enabled);

//! Stop the worker thread and free all resources.
void
u_room_scan_live_destroy(struct u_room_scan_live **ptr);

//! Enable (resetting the voxel grid on fresh start) or pause live room scanning at runtime.
void
u_room_scan_live_set_enabled(struct u_room_scan_live *live, bool enabled);

//! Return true if live scanning is currently active.
bool
u_room_scan_live_is_enabled(struct u_room_scan_live *live);

//! Queue a synchronized stereo pair + 6DoF head pose for background fusion.
//! Returns false (non-blocking) if disabled, gated by motion/rate, or if the worker is busy.
bool
u_room_scan_live_enqueue(struct u_room_scan_live *live,
                         struct xrt_frame *left,
                         struct xrt_frame *right,
                         const struct xrt_space_relation *head_relation);

//! Copy the latest fused surface triangles, auto-estimated floor height, and candidate polygon.
void
u_room_scan_live_snapshot(struct u_room_scan_live *live, struct u_room_scan_live_mesh *out);

//! Register or clear the process-local active scanner for the display frontend and IPC.
void
u_room_scan_live_set_active(struct u_room_scan_live *live);

//! Return true if a calibrated live room scanner is registered in this process.
bool
u_room_scan_live_available(void);

//! Snapshot from the process-local active scanner when enabled.
bool
u_room_scan_live_snapshot_active(struct u_room_scan_live_mesh *out);

//! Apply an IPC room-scan control action (STATUS/START/STOP/STAGE_CANDIDATE) to the active scanner.
bool
u_room_scan_live_control_active(enum u_room_scan_control_action action,
                                struct u_room_scan_live_status *out_status,
                                struct u_play_area_polygon *out_candidate);

#ifdef __cplusplus
}
#endif
