// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "xrt/xrt_defines.h"
#include "xrt/xrt_config_os.h"

#ifdef __cplusplus
extern "C" {
#endif

#define U_PLAY_AREA_MAX_POINTS 32

struct u_play_area_polygon
{
	struct xrt_vec2 points[U_PLAY_AREA_MAX_POINTS]; // Tracking-origin X and Z in metres.
	uint32_t count;
	float floor_y;
};

enum u_play_area_action
{
	U_PLAY_AREA_BEGIN,
	U_PLAY_AREA_REVIEW,
	U_PLAY_AREA_ADD,
	U_PLAY_AREA_UNDO,
	U_PLAY_AREA_CONFIRM,
	U_PLAY_AREA_CANCEL,
	U_PLAY_AREA_STATUS,
	U_PLAY_AREA_ADD_HEAD,
	U_PLAY_AREA_REVIEW_SCAN,
	U_PLAY_AREA_BEGIN_SCAN,
	U_PLAY_AREA_SET_FLOOR_FROM_CONTROLLER,
	U_PLAY_AREA_SETUP_BEGIN,
	U_PLAY_AREA_SETUP_REVIEW,
	U_PLAY_AREA_SETUP_REVIEW_SCAN,
	U_PLAY_AREA_SETUP_ROOM_SCAN,
	U_PLAY_AREA_SETUP_STATUS,
	U_PLAY_AREA_SETUP_CANCEL,
};

enum u_play_area_edit_result
{
	U_PLAY_AREA_EDIT_NONE,
	U_PLAY_AREA_EDIT_SAVED,
	U_PLAY_AREA_EDIT_CANCELLED,
	U_PLAY_AREA_EDIT_TRACKING_LOST,
};

#define U_PLAY_AREA_CONTROLLER_GRIP_HEIGHT_M 0.03f

struct u_play_area_view
{
	struct u_play_area_polygon polygon;
	bool editing;
	bool confirmed;
	bool scan_session_active;
	bool has_pointer;
	bool floor_ready;
	bool live_scan;
	bool live_candidate;
	enum u_play_area_edit_result edit_result;
	struct xrt_vec3 pointer;
};

bool
u_play_area_valid(const struct u_play_area_polygon *polygon);

//! Signed distance to the perimeter. Positive inside.
float
u_play_area_distance(const struct u_play_area_polygon *polygon, struct xrt_vec2 point);

#ifdef XRT_OS_OSX
//! Enable the process-local state only in the service's configured WSI display owner.
void
u_play_area_enable(void);

bool
u_play_area_enabled(void);

void
u_play_area_snapshot(struct u_play_area_view *out);

//! Apply an editor action. `value` is a new point or the floor Y for BEGIN.
bool
u_play_area_update(enum u_play_area_action action, struct xrt_vec3 value);

//! Bind scan previews to the live recorder and its tracking origin.
void
u_play_area_set_scan_session(const char *dir, const char *session_id);

void
u_play_area_clear_scan_session(const char *session_id);

void
u_play_area_invalidate(void);

void
u_play_area_set_pointer(const struct xrt_vec3 *point);

//! Refresh the automatic draft while the user has neither drawn nor measured the floor.
void
u_play_area_refresh_live_scan(bool has_floor, float floor_y, const struct u_play_area_polygon *candidate);

//! Stage a validated polygon directly into the editor draft for live preview.
bool
u_play_area_stage_polygon(const struct u_play_area_polygon *polygon);

//! Apply an automatic 4-DoF relocalization transform to the saved polygon in memory and mark it confirmed.
bool
u_play_area_apply_relocalization(float tx, float ty, float tz, float yaw);

//! Register an optional callback invoked after a play area is confirmed and saved.
void
u_play_area_set_confirm_callback(void (*callback)(void));

#endif
#ifdef __cplusplus
}
#endif
