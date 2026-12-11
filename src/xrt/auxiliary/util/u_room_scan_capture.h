// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "xrt/xrt_defines.h"
#include "xrt/xrt_frame.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct u_room_scan_capture
{
	char dir[4096];
	uint32_t max_keyframes;
	uint32_t captured_count;
	int64_t last_capture_ns;
	struct xrt_pose last_pose;
	bool enabled;
	bool has_last;
};

//! Initialize opt-in posed stereo keyframe capture. Disabled when @p dir is NULL or empty.
void
u_room_scan_capture_init(struct u_room_scan_capture *cap, const char *dir, uint32_t max_keyframes);

//! Return true if this timestamped 6DoF head pose qualifies as a new stereo keyframe.
bool
u_room_scan_capture_should_record(const struct u_room_scan_capture *cap,
                                  int64_t timestamp_ns,
                                  const struct xrt_space_relation *head_relation);

//! Write a synchronized stereo pair and its 6DoF pose to the capture directory.
bool
u_room_scan_capture_write(struct u_room_scan_capture *cap,
                          const struct xrt_frame *left,
                          const struct xrt_frame *right,
                          const struct xrt_space_relation *head_relation,
                          bool has_floor_y,
                          float floor_y);

#ifdef __cplusplus
}
#endif
