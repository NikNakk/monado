// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "util/u_passthrough_calibration.h"
#include "util/u_play_area.h"
#include "xrt/xrt_defines.h"
#include "xrt/xrt_frame.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define U_PLAY_AREA_RELOC_MAX_ANCHORS 2048

struct u_play_area_reloc_anchor
{
	float x;
	float y;
	float z;
	uint8_t desc[32];
};

struct u_play_area_reloc_transform
{
	float tx;
	float ty;
	float tz;
	float yaw;
	uint32_t inliers;
	float rmse_m;
};

struct u_play_area_reloc;

//! Solve a gravity-aligned 4-DoF transform (R_y(yaw) * p_saved + t = p_curr) via 2-point RANSAC + refinement.
bool
u_play_area_reloc_solve_4dof(const struct xrt_vec3 *saved_pts,
                             const struct xrt_vec3 *curr_pts,
                             size_t count,
                             float inlier_thresh_m,
                             struct u_play_area_reloc_transform *out);

//! Transform a play-area polygon and its floor_y by a 4-DoF transform.
void
u_play_area_reloc_transform_polygon(const struct u_play_area_polygon *in,
                                    const struct u_play_area_reloc_transform *t,
                                    struct u_play_area_polygon *out);

//! Persist privacy-safe 3D descriptors (no camera images) atomically.
bool
u_play_area_reloc_save_anchors(const char *path,
                               const struct u_play_area_reloc_anchor *anchors,
                               size_t count);

//! Load previously saved 3D descriptors.
bool
u_play_area_reloc_load_anchors(const char *path,
                               struct u_play_area_reloc_anchor *out,
                               size_t capacity,
                               size_t *out_count);

bool
u_play_area_reloc_default_anchor_path(char out_path[4096]);

struct u_play_area_reloc *
u_play_area_reloc_create(const struct u_passthrough_calibration *cal, uint32_t width, uint32_t height);

void
u_play_area_reloc_destroy(struct u_play_area_reloc **ptr);

//! True while background relocalization needs passthrough camera frames (bounded by a short timeout).
bool
u_play_area_reloc_needs_camera(struct u_play_area_reloc *reloc, bool client_active);

//! Non-blocking enqueue of a stereo pair for either anchor capture (while editing) or relocalization.
bool
u_play_area_reloc_enqueue(struct u_play_area_reloc *reloc,
                          struct xrt_frame *left,
                          struct xrt_frame *right,
                          const struct xrt_space_relation *head_relation,
                          bool editing);

//! Called when the user confirms a play area so captured anchors are saved alongside play-area-v1.txt.
void
u_play_area_reloc_notify_confirmed_active(void);

#ifdef __cplusplus
}
#endif
