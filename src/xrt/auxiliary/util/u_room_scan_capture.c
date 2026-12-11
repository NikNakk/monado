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
#include <pthread.h>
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

#ifdef XRT_OS_UNIX
struct room_scan_keyframe
{
	struct xrt_frame *left;
	struct xrt_frame *right;
	struct xrt_pose pose;
	uint32_t index;
	bool has_floor_y;
	float floor_y;
};

struct u_room_scan_writer
{
	pthread_t thread;
	pthread_mutex_t mutex;
	pthread_cond_t ready;
	// One waiting keyframe, in addition to the one being written.
	struct room_scan_keyframe pending;
	bool stopping;
	char manifest[ROOM_SCAN_HARD_MAX_KEYFRAMES * 1024];
	size_t manifest_size;
};

static void *
room_scan_writer_run(void *ptr);

static bool
create_session_id(char out[U_ROOM_SCAN_SESSION_ID_SIZE])
{
	unsigned char bytes[16];
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd < 0) {
		return false;
	}
	ssize_t size;
	do {
		size = read(fd, bytes, sizeof(bytes));
	} while (size < 0 && errno == EINTR);
	close(fd);
	if (size != sizeof(bytes)) {
		return false;
	}
	for (size_t i = 0; i < sizeof(bytes); i++) {
		snprintf(out + i * 2, 3, "%02x", (unsigned)bytes[i]);
	}
	return true;
}
#endif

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
#ifdef XRT_OS_UNIX
	int written = snprintf(cap->dir, sizeof(cap->dir), "%s", dir);
	if (written <= 0 || (size_t)written + sizeof("/" U_ROOM_SCAN_CANDIDATE_NAME) > sizeof(cap->dir)) {
		return;
	}
	if (mkdir(cap->dir, 0700) != 0) {
		U_LOG_W("Room scan capture: cannot create new directory '%s': %s", cap->dir, strerror(errno));
		return;
	}
	struct u_room_scan_writer *writer = calloc(1, sizeof(*writer));
	if (writer == NULL || !create_session_id(cap->session_id) || pthread_mutex_init(&writer->mutex, NULL) != 0) {
		goto remove_directory;
	}
	if (pthread_cond_init(&writer->ready, NULL) != 0) {
		goto destroy_mutex;
	}
	if (max_keyframes == 0) {
		max_keyframes = ROOM_SCAN_DEFAULT_MAX_KEYFRAMES;
	} else if (max_keyframes > ROOM_SCAN_HARD_MAX_KEYFRAMES) {
		max_keyframes = ROOM_SCAN_HARD_MAX_KEYFRAMES;
	}
	cap->max_keyframes = max_keyframes;
	cap->writer = writer;
	if (pthread_create(&writer->thread, NULL, room_scan_writer_run, cap) == 0) {
		return;
	}
	cap->writer = NULL;
	pthread_cond_destroy(&writer->ready);
destroy_mutex:
	pthread_mutex_destroy(&writer->mutex);
remove_directory:
	free(writer);
	rmdir(cap->dir);
	U_LOG_W("Room scan capture: cannot start writer for '%s'", cap->dir);
#else
	(void)max_keyframes;
#endif
}

bool
u_room_scan_capture_should_record(const struct u_room_scan_capture *cap,
                                  int64_t timestamp_ns,
                                  const struct xrt_space_relation *head_relation)
{
	if (cap == NULL || cap->writer == NULL || cap->queued_count >= cap->max_keyframes || head_relation == NULL) {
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

void
u_room_scan_capture_destroy(struct u_room_scan_capture *cap)
{
#ifdef XRT_OS_UNIX
	struct u_room_scan_writer *writer = cap->writer;
	if (writer == NULL) {
		return;
	}
	pthread_mutex_lock(&writer->mutex);
	writer->stopping = true;
	pthread_cond_signal(&writer->ready);
	pthread_mutex_unlock(&writer->mutex);
	pthread_join(writer->thread, NULL);
	pthread_cond_destroy(&writer->ready);
	pthread_mutex_destroy(&writer->mutex);
	free(writer);
	cap->writer = NULL;
#else
	(void)cap;
#endif
}

bool
u_room_scan_capture_enqueue(struct u_room_scan_capture *cap,
                            struct xrt_frame *left,
                            struct xrt_frame *right,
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
	if (left->format != XRT_FORMAT_BC4 && left->format != XRT_FORMAT_L8) {
		return false;
	}
	if (llabs(left->timestamp - right->timestamp) >= ROOM_SCAN_MAX_PAIR_SKEW_NS ||
	    !u_room_scan_capture_should_record(cap, left->timestamp, head_relation)) {
		return false;
	}

	struct u_room_scan_writer *writer = cap->writer;
	if (pthread_mutex_trylock(&writer->mutex) != 0) {
		return false;
	}
	bool queued = writer->pending.left == NULL;
	if (queued) {
		struct room_scan_keyframe *keyframe = &writer->pending;
		xrt_frame_reference(&keyframe->left, left);
		xrt_frame_reference(&keyframe->right, right);
		keyframe->pose = head_relation->pose;
		keyframe->index = cap->queued_count++;
		keyframe->has_floor_y = has_floor_y;
		keyframe->floor_y = floor_y;
		cap->last_capture_ns = left->timestamp;
		cap->last_pose = head_relation->pose;
		cap->has_last = true;
		pthread_cond_signal(&writer->ready);
	}
	pthread_mutex_unlock(&writer->mutex);
	return queued;
#endif
}

#ifdef XRT_OS_UNIX
static bool
write_keyframe(const struct u_room_scan_capture *cap, const struct room_scan_keyframe *keyframe)
{
	const struct xrt_frame *left = keyframe->left;
	const struct xrt_frame *right = keyframe->right;
	const char *ext = left->format == XRT_FORMAT_BC4 ? "bc4" : "raw";
	const char *fmt = left->format == XRT_FORMAT_BC4 ? "bc4" : "l8";
	const uint32_t idx = keyframe->index;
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

	const struct xrt_pose *p = &keyframe->pose;
	char floor_buf[64] = "null";
	if (keyframe->has_floor_y && isfinite(keyframe->floor_y)) {
		snprintf(floor_buf, sizeof(floor_buf), "%.6f", keyframe->floor_y);
	}
	char line[1024];
	int line_len = snprintf(line, sizeof(line),
	                        "{\"index\":%u,\"timestamp_ns\":%" PRId64
	                        ",\"width\":%u,\"height\":%u,\"format\":\"%s\","
	                        "\"left\":\"%s\",\"right\":\"%s\","
	                        "\"head_pose\":{\"position\":{\"x\":%.6f,\"y\":%.6f,\"z\":%.6f},"
	                        "\"orientation\":{\"x\":%.7f,\"y\":%.7f,\"z\":%.7f,\"w\":%.7f}},"
	                        "\"floor_y\":%s,\"capture_session\":\"%s\"}\n",
	                        idx, left->timestamp, left->width, left->height, fmt, left_name, right_name,
	                        p->position.x, p->position.y, p->position.z, p->orientation.x, p->orientation.y,
	                        p->orientation.z, p->orientation.w, floor_buf, cap->session_id);
	if (line_len <= 0 || (size_t)line_len >= sizeof(line)) {
		return false;
	}

	struct u_room_scan_writer *writer = cap->writer;
	size_t manifest_size = writer->manifest_size + (size_t)line_len;
	memcpy(writer->manifest + writer->manifest_size, line, (size_t)line_len);
	if (u_file_write_private_atomic(left_path, left->data, left->size) != 0 ||
	    u_file_write_private_atomic(right_path, right->data, right->size) != 0 ||
	    u_file_write_private_atomic(manifest_path, writer->manifest, manifest_size) != 0) {
		unlink(left_path);
		unlink(right_path);
		return false;
	}
	writer->manifest_size = manifest_size;
	return true;
}

static void *
room_scan_writer_run(void *ptr)
{
	const struct u_room_scan_capture *cap = ptr;
	struct u_room_scan_writer *writer = cap->writer;
	pthread_mutex_lock(&writer->mutex);
	while (true) {
		while (writer->pending.left == NULL && !writer->stopping) {
			pthread_cond_wait(&writer->ready, &writer->mutex);
		}
		if (writer->pending.left == NULL) {
			break;
		}
		struct room_scan_keyframe keyframe = writer->pending;
		writer->pending = (struct room_scan_keyframe){0};
		pthread_mutex_unlock(&writer->mutex);

		if (!write_keyframe(cap, &keyframe)) {
			U_LOG_W("Room scan capture: failed to save keyframe %u in '%s'", keyframe.index, cap->dir);
		}
		xrt_frame_reference(&keyframe.left, NULL);
		xrt_frame_reference(&keyframe.right, NULL);

		pthread_mutex_lock(&writer->mutex);
	}
	pthread_mutex_unlock(&writer->mutex);
	return NULL;
}
#endif
