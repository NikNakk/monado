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

struct u_room_scan_writer;

#define U_ROOM_SCAN_SESSION_ID_SIZE 33
#define U_ROOM_SCAN_CANDIDATE_NAME "play-area-candidate-v1.txt"

struct u_room_scan_capture
{
	char dir[4096];
	uint32_t max_keyframes;
	uint32_t queued_count;
	char session_id[U_ROOM_SCAN_SESSION_ID_SIZE];
	struct u_room_scan_writer *writer;
	int64_t last_capture_ns;
	struct xrt_pose last_pose;
	bool has_last;
};

//! Start a writer and create an exclusive capture directory. Its parent must exist.
void
u_room_scan_capture_init(struct u_room_scan_capture *cap, const char *dir, uint32_t max_keyframes);

//! Return true if this timestamped 6DoF head pose qualifies as a new stereo keyframe.
bool
u_room_scan_capture_should_record(const struct u_room_scan_capture *cap,
                                  int64_t timestamp_ns,
                                  const struct xrt_space_relation *head_relation);

//! Drain the queue and release the writer.
void
u_room_scan_capture_destroy(struct u_room_scan_capture *cap);

//! Queue a synchronized stereo pair and its 6DoF pose, or drop it if the writer is busy.
bool
u_room_scan_capture_enqueue(struct u_room_scan_capture *cap,
                            struct xrt_frame *left,
                            struct xrt_frame *right,
                            const struct xrt_space_relation *head_relation,
                            bool has_floor_y,
                            float floor_y);

#ifdef __cplusplus
}
#endif
