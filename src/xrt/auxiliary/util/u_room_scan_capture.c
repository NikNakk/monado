// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0

#include "util/u_room_scan_capture.h"
#include "xrt/xrt_config_os.h"
#include "util/u_file.h"
#include "util/u_logging.h"
#include "util/u_time.h"
#include "math/m_api.h"
#include "math/m_vec3.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef XRT_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define ROOM_SCAN_DEFAULT_MAX_KEYFRAMES 60
#define ROOM_SCAN_HARD_MAX_KEYFRAMES 200
#define ROOM_SCAN_MIN_INTERVAL_NS (200 * U_TIME_1MS_IN_NS)
#define ROOM_SCAN_MAX_PAIR_SKEW_NS (5 * U_TIME_1MS_IN_NS)
#define ROOM_SCAN_MIN_TRANSLATION_M 0.15f
#define ROOM_SCAN_MIN_ROTATION_RAD 0.17453293f // 10 degrees
#define ROOM_SCAN_MAX_ANGULAR_SPEED_RAD_S 1.2f

static float
quat_angle_rad(const struct xrt_quat *a, const struct xrt_quat *b)
{
	float dot = fabsf(a->x * b->x + a->y * b->y + a->z * b->z + a->w * b->w);
	if (dot > 1.0f) {
		dot = 1.0f;
	}
	return 2.0f * acosf(dot);
}

void
u_room_scan_capture_init(struct u_room_scan_capture *cap, const char *dir, uint32_t max_keyframes)
{
	memset(cap, 0, sizeof(*cap));
	if (dir == NULL || dir[0] == '\0') {
		return;
	}
	int written = snprintf(cap->dir, sizeof(cap->dir), "%s", dir);
	if (written <= 0 || (size_t)written >= sizeof(cap->dir)) {
		return;
	}
#ifdef XRT_OS_UNIX
	if (mkdir(cap->dir, 0700) != 0 && errno != EEXIST) {
		U_LOG_W("Room scan capture: failed to create directory '%s' (errno=%d)", cap->dir, errno);
		return;
	}
#else
	return;
#endif
	if (max_keyframes == 0) {
		max_keyframes = ROOM_SCAN_DEFAULT_MAX_KEYFRAMES;
	} else if (max_keyframes > ROOM_SCAN_HARD_MAX_KEYFRAMES) {
		max_keyframes = ROOM_SCAN_HARD_MAX_KEYFRAMES;
	}
	cap->max_keyframes = max_keyframes;
	cap->enabled = true;
}

bool
u_room_scan_capture_should_record(const struct u_room_scan_capture *cap,
                                  int64_t timestamp_ns,
                                  const struct xrt_space_relation *head_relation)
{
	if (cap == NULL || !cap->enabled || cap->captured_count >= cap->max_keyframes || head_relation == NULL) {
		return false;
	}
	const enum xrt_space_relation_flags required =
	    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
	    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT;
	if ((head_relation->relation_flags & required) != required) {
		return false;
	}
	const struct xrt_pose *pose = &head_relation->pose;
	if (!isfinite(pose->position.x) || !isfinite(pose->position.y) || !isfinite(pose->position.z) ||
	    !math_quat_validate(&pose->orientation)) {
		return false;
	}
	if ((head_relation->relation_flags & XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT) != 0) {
		if (m_vec3_len(head_relation->angular_velocity) > ROOM_SCAN_MAX_ANGULAR_SPEED_RAD_S) {
			return false;
		}
	}
	if (!cap->has_last) {
		return true;
	}
	if (timestamp_ns - cap->last_capture_ns < ROOM_SCAN_MIN_INTERVAL_NS) {
		return false;
	}
	const float dist = m_vec3_len(m_vec3_sub(pose->position, cap->last_pose.position));
	const float angle = quat_angle_rad(&pose->orientation, &cap->last_pose.orientation);
	return dist >= ROOM_SCAN_MIN_TRANSLATION_M || angle >= ROOM_SCAN_MIN_ROTATION_RAD;
}

bool
u_room_scan_capture_write(struct u_room_scan_capture *cap,
                          const struct xrt_frame *left,
                          const struct xrt_frame *right,
                          const struct xrt_space_relation *head_relation,
                          bool has_floor_y,
                          float floor_y)
{
#ifndef XRT_OS_UNIX
	(void)cap;
	(void)left;
	(void)right;
	(void)head_relation;
	(void)has_floor_y;
	(void)floor_y;
	return false;
#else
	if (left == NULL || right == NULL || left->data == NULL || right->data == NULL || left->size == 0 ||
	    left->size != right->size || left->width != right->width || left->height != right->height ||
	    left->format != right->format) {
		return false;
	}
	const char *ext = NULL;
	const char *fmt = NULL;
	if (left->format == XRT_FORMAT_BC4) {
		ext = "bc4";
		fmt = "bc4";
	} else if (left->format == XRT_FORMAT_L8) {
		ext = "raw";
		fmt = "l8";
	} else {
		return false;
	}
	if (llabs(left->timestamp - right->timestamp) >= ROOM_SCAN_MAX_PAIR_SKEW_NS) {
		return false;
	}
	if (!u_room_scan_capture_should_record(cap, left->timestamp, head_relation)) {
		return false;
	}

	const uint32_t idx = cap->captured_count;
	char left_name[64], right_name[64];
	char left_path[4096], right_path[4096], manifest_path[4096];
	snprintf(left_name, sizeof(left_name), "kf_%04u_left.%s", idx, ext);
	snprintf(right_name, sizeof(right_name), "kf_%04u_right.%s", idx, ext);
	int n0 = snprintf(left_path, sizeof(left_path), "%s/%s", cap->dir, left_name);
	int n1 = snprintf(right_path, sizeof(right_path), "%s/%s", cap->dir, right_name);
	int n2 = snprintf(manifest_path, sizeof(manifest_path), "%s/keyframes.jsonl", cap->dir);
	if (n0 <= 0 || (size_t)n0 >= sizeof(left_path) || n1 <= 0 || (size_t)n1 >= sizeof(right_path) || n2 <= 0 ||
	    (size_t)n2 >= sizeof(manifest_path)) {
		return false;
	}

	if (u_file_write_private_atomic(left_path, left->data, left->size) != 0 ||
	    u_file_write_private_atomic(right_path, right->data, right->size) != 0) {
		return false;
	}

	const struct xrt_pose *p = &head_relation->pose;
	char floor_buf[64] = "null";
	if (has_floor_y && isfinite(floor_y)) {
		snprintf(floor_buf, sizeof(floor_buf), "%.6f", floor_y);
	}
	char line[1024];
	int line_len = snprintf(
	    line, sizeof(line),
	    "{\"index\":%u,\"timestamp_ns\":%" PRId64 ",\"width\":%u,\"height\":%u,\"format\":\"%s\","
	    "\"left\":\"%s\",\"right\":\"%s\","
	    "\"head_pose\":{\"position\":{\"x\":%.6f,\"y\":%.6f,\"z\":%.6f},"
	    "\"orientation\":{\"x\":%.7f,\"y\":%.7f,\"z\":%.7f,\"w\":%.7f}},"
	    "\"floor_y\":%s}\n",
	    idx, left->timestamp, left->width, left->height, fmt, left_name, right_name, p->position.x, p->position.y,
	    p->position.z, p->orientation.x, p->orientation.y, p->orientation.z, p->orientation.w, floor_buf);
	if (line_len <= 0 || (size_t)line_len >= sizeof(line)) {
		return false;
	}

	int fd = open(manifest_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
	if (fd < 0) {
		return false;
	}
	ssize_t written = write(fd, line, (size_t)line_len);
	int close_ret = close(fd);
	if (written != line_len || close_ret != 0) {
		return false;
	}

	cap->captured_count++;
	cap->last_capture_ns = left->timestamp;
	cap->last_pose = *p;
	cap->has_last = true;
	return true;
#endif
}
