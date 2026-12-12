// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0

#include "util/u_play_area.h"
#include "util/u_misc.h"

#include <math.h>

static float
cross(struct xrt_vec2 a, struct xrt_vec2 b, struct xrt_vec2 c)
{
	return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

static bool
on_segment(struct xrt_vec2 a, struct xrt_vec2 b, struct xrt_vec2 p)
{
	return fabsf(cross(a, b, p)) < 1e-6f && p.x >= fminf(a.x, b.x) && p.x <= fmaxf(a.x, b.x) &&
	       p.y >= fminf(a.y, b.y) && p.y <= fmaxf(a.y, b.y);
}

static bool
intersects(struct xrt_vec2 a, struct xrt_vec2 b, struct xrt_vec2 c, struct xrt_vec2 d)
{
	return (cross(a, b, c) * cross(a, b, d) < 0 && cross(c, d, a) * cross(c, d, b) < 0) || on_segment(a, b, c) ||
	       on_segment(a, b, d) || on_segment(c, d, a) || on_segment(c, d, b);
}

bool
u_play_area_valid(const struct u_play_area_polygon *polygon)
{
	const uint32_t count = polygon->count;
	if (count < 3 || count > U_PLAY_AREA_MAX_POINTS || !isfinite(polygon->floor_y)) {
		return false;
	}

	double twice_area = 0;
	for (uint32_t i = 0; i < count; i++) {
		const struct xrt_vec2 a = polygon->points[i];
		const struct xrt_vec2 b = polygon->points[(i + 1) % count];
		if (!isfinite(a.x) || !isfinite(a.y) || hypotf(a.x - b.x, a.y - b.y) < 0.05f) {
			return false;
		}
		twice_area += (double)a.x * b.y - (double)b.x * a.y;
		for (uint32_t j = i + 2; j < count; j++) {
			if (i == 0 && j == count - 1) {
				continue; // First and last edges are neighbours.
			}
			if (intersects(a, b, polygon->points[j], polygon->points[(j + 1) % count])) {
				return false;
			}
		}
	}
	return fabs(twice_area) >= 0.2;
}

float
u_play_area_distance(const struct u_play_area_polygon *polygon, struct xrt_vec2 point)
{
	if (polygon->count < 3 || polygon->count > U_PLAY_AREA_MAX_POINTS) {
		return -INFINITY;
	}

	bool inside = false;
	float distance = INFINITY;
	for (uint32_t i = 0; i < polygon->count; i++) {
		const struct xrt_vec2 a = polygon->points[i];
		const struct xrt_vec2 b = polygon->points[(i + 1) % polygon->count];
		const float dx = b.x - a.x;
		const float dz = b.y - a.y;
		const float length_sq = dx * dx + dz * dz;
		if (length_sq == 0) {
			continue;
		}
		const float t = fminf(1, fmaxf(0, ((point.x - a.x) * dx + (point.y - a.y) * dz) / length_sq));
		distance = fminf(distance, hypotf(point.x - a.x - t * dx, point.y - a.y - t * dz));
		if ((a.y > point.y) != (b.y > point.y) && point.x < a.x + dx * (point.y - a.y) / dz) {
			inside = !inside;
		}
	}
	return inside ? distance : -distance;
}

#ifdef XRT_OS_OSX
#include "util/u_file.h"
#include "util/u_room_scan_capture.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>

static pthread_mutex_t play_area_lock = PTHREAD_MUTEX_INITIALIZER;
static bool enabled;
static bool editing;
static bool reviewing_scan;
static bool live_scan;
static bool live_candidate;
static bool floor_ready;
static bool manual_floor;
static enum u_play_area_edit_result edit_result;
static bool confirmed;
static bool has_pointer;
static struct xrt_vec3 pointer;
static struct u_play_area_polygon saved;
static struct u_play_area_polygon draft;
static void (*confirm_callback)(void);
static char scan_session[U_ROOM_SCAN_SESSION_ID_SIZE];
static char scan_candidate_path[4096];

static bool
play_area_path(char path[4096])
{
	const char *override = getenv("XRT_MACOS_PLAY_AREA_FILE");
	int size = override != NULL ? snprintf(path, 4096, "%s", override)
	                            : u_file_get_path_in_config_dir("play-area-v1.txt", path, 4096);
	return size > 0 && size < 4096;
}

static bool
read_polygon(FILE *file, struct u_play_area_polygon *polygon)
{
	struct u_play_area_polygon result = {0};
	unsigned count = 0;
	bool ok = fscanf(file, "%u %f", &count, &result.floor_y) == 2 && count <= U_PLAY_AREA_MAX_POINTS;
	for (unsigned i = 0; ok && i < count; i++) {
		ok = fscanf(file, "%f %f", &result.points[i].x, &result.points[i].y) == 2;
	}
	char extra;
	ok = ok && fscanf(file, " %c", &extra) == EOF;
	result.count = count;
	if (!ok || !u_play_area_valid(&result)) {
		return false;
	}
	*polygon = result;
	return true;
}

static bool
load_polygon(const char *path, const char *session_id, struct u_play_area_polygon *polygon)
{
	FILE *file = fopen(path, "r");
	if (file == NULL) {
		return false;
	}
	bool ok = true;
	if (session_id != NULL) {
		char expected[sizeof("room-scan-v1 \n") + U_ROOM_SCAN_SESSION_ID_SIZE];
		char header[sizeof(expected)];
		snprintf(expected, sizeof(expected), "room-scan-v1 %s\n", session_id);
		ok = fgets(header, sizeof(header), file) != NULL && strcmp(header, expected) == 0;
	}
	ok = ok && read_polygon(file, polygon);
	fclose(file);
	return ok;
}

static bool
save_polygon(const struct u_play_area_polygon *polygon)
{
	char path[4096], buffer[2048];
	if (!play_area_path(path)) {
		return false;
	}
	if (getenv("XRT_MACOS_PLAY_AREA_FILE") == NULL) {
		char directory[4096];
		int size = u_file_get_config_dir(directory, sizeof(directory));
		if (size <= 0 || (size_t)size >= sizeof(directory) ||
		    (mkdir(directory, 0700) != 0 && errno != EEXIST)) {
			return false;
		}
	}
	int used = snprintf(buffer, sizeof(buffer), "%u %.9g\n", polygon->count, polygon->floor_y);
	if (used < 0 || (size_t)used >= sizeof(buffer)) {
		return false;
	}
	for (uint32_t i = 0; i < polygon->count; i++) {
		const struct xrt_vec2 point = polygon->points[i];
		int size = snprintf(buffer + used, sizeof(buffer) - used, "%.9g %.9g\n", point.x, point.y);
		if (size < 0 || (size_t)size >= sizeof(buffer) - used) {
			return false;
		}
		used += size;
	}
	return u_file_write_private_atomic(path, buffer, used) == 0;
}

void
u_play_area_enable(void)
{
	pthread_mutex_lock(&play_area_lock);
	if (!enabled) {
		// Saved coordinates need a preview and a new confirmation after restart.
		char path[4096];
		if (play_area_path(path)) {
			load_polygon(path, NULL, &saved);
		}
		enabled = true;
	}
	pthread_mutex_unlock(&play_area_lock);
}

bool
u_play_area_enabled(void)
{
	pthread_mutex_lock(&play_area_lock);
	bool result = enabled;
	pthread_mutex_unlock(&play_area_lock);
	return result;
}

void
u_play_area_snapshot(struct u_play_area_view *out)
{
	pthread_mutex_lock(&play_area_lock);
	*out = (struct u_play_area_view){
	    .polygon = editing ? draft : saved,
	    .editing = editing,
	    .confirmed = confirmed,
	    .scan_session_active = scan_session[0] != '\0',
	    .has_pointer = editing && has_pointer,
	    .floor_ready = editing && floor_ready,
	    .live_scan = editing && live_scan,
	    .live_candidate = editing && live_candidate,
	    .edit_result = edit_result,
	    .pointer = pointer,
	};
	pthread_mutex_unlock(&play_area_lock);
}

void
u_play_area_set_scan_session(const char *dir, const char *session_id)
{
	pthread_mutex_lock(&play_area_lock);
	int size = snprintf(scan_candidate_path, sizeof(scan_candidate_path), "%s/%s", dir, U_ROOM_SCAN_CANDIDATE_NAME);
	scan_session[0] = '\0';
	if (size > 0 && (size_t)size < sizeof(scan_candidate_path)) {
		snprintf(scan_session, sizeof(scan_session), "%s", session_id);
	}
	pthread_mutex_unlock(&play_area_lock);
}

void
u_play_area_clear_scan_session(const char *session_id)
{
	pthread_mutex_lock(&play_area_lock);
	if (strcmp(scan_session, session_id) == 0) {
		scan_session[0] = '\0';
		if (reviewing_scan) {
			reviewing_scan = false;
			editing = false;
			edit_result = U_PLAY_AREA_EDIT_TRACKING_LOST;
			has_pointer = false;
		}
	}
	pthread_mutex_unlock(&play_area_lock);
}

static bool
review_scan(void)
{
	char path[sizeof(scan_candidate_path)];
	char session_id[sizeof(scan_session)];
	pthread_mutex_lock(&play_area_lock);
	const bool available = enabled && !editing && scan_session[0] != '\0';
	memcpy(path, scan_candidate_path, sizeof(path));
	memcpy(session_id, scan_session, sizeof(session_id));
	pthread_mutex_unlock(&play_area_lock);

	struct u_play_area_polygon candidate;
	if (!available || !load_polygon(path, session_id, &candidate)) {
		return false;
	}
	pthread_mutex_lock(&play_area_lock);
	const bool ok = !editing && strcmp(scan_session, session_id) == 0;
	if (ok) {
		draft = candidate;
		live_scan = false;
		live_candidate = false;
		floor_ready = true;
		manual_floor = false;
		edit_result = U_PLAY_AREA_EDIT_NONE;
		reviewing_scan = true;
		has_pointer = false;
		editing = true;
	}
	pthread_mutex_unlock(&play_area_lock);
	return ok;
}

bool
u_play_area_update(enum u_play_area_action action, struct xrt_vec3 value)
{
	if (action == U_PLAY_AREA_REVIEW_SCAN) {
		return review_scan();
	}
	pthread_mutex_lock(&play_area_lock);
	bool ok = enabled;
	if (!ok) {
		pthread_mutex_unlock(&play_area_lock);
		return false;
	}

	switch (action) {
	case U_PLAY_AREA_BEGIN:
	case U_PLAY_AREA_BEGIN_SCAN:
		ok = !editing && isfinite(value.y);
		if (ok) {
			has_pointer = false;
			draft = (struct u_play_area_polygon){.floor_y = value.y};
			live_scan = action == U_PLAY_AREA_BEGIN_SCAN;
			live_candidate = false;
			floor_ready = !live_scan;
			manual_floor = false;
			reviewing_scan = false;
			edit_result = U_PLAY_AREA_EDIT_NONE;
			editing = true;
		}
		break;
	case U_PLAY_AREA_REVIEW:
		ok = !editing && saved.count > 0;
		if (ok) {
			has_pointer = false;
			draft = saved;
			live_scan = false;
			live_candidate = false;
			floor_ready = true;
			manual_floor = false;
			edit_result = U_PLAY_AREA_EDIT_NONE;
			editing = true;
		}
		break;
	case U_PLAY_AREA_ADD:
		ok = editing && floor_ready && !live_candidate && draft.count < U_PLAY_AREA_MAX_POINTS &&
		     isfinite(value.x) && isfinite(value.z);
		if (ok) {
			draft.points[draft.count++] = (struct xrt_vec2){value.x, value.z};
		}
		break;
	case U_PLAY_AREA_UNDO:
		ok = editing && draft.count > 0;
		if (ok) {
			if (live_candidate) {
				draft.count = 0;
				live_candidate = false;
				manual_floor = true; // Keep the previewed floor while drawing a replacement boundary.
			} else {
				draft.count--;
			}
		}
		break;
	case U_PLAY_AREA_SET_FLOOR_FROM_CONTROLLER:
		ok = editing && isfinite(value.y);
		if (ok) {
			draft = (struct u_play_area_polygon){.floor_y = value.y};
			reviewing_scan = false;
			live_candidate = false;
			has_pointer = false;
			floor_ready = true;
			manual_floor = true;
		}
		break;
	case U_PLAY_AREA_CONFIRM:
		ok = editing && floor_ready && u_play_area_valid(&draft) && save_polygon(&draft);
		if (ok) {
			saved = draft;
			edit_result = U_PLAY_AREA_EDIT_SAVED;
			reviewing_scan = false;
			confirmed = true;
			editing = false;
		}
		break;
	case U_PLAY_AREA_CANCEL:
		if (editing) {
			edit_result = U_PLAY_AREA_EDIT_CANCELLED;
		}
		reviewing_scan = false;
		editing = false;
		has_pointer = false;
		break;
	case U_PLAY_AREA_STATUS: break;
	default: ok = false; break;
	}
	void (*cb)(void) = (action == U_PLAY_AREA_CONFIRM && ok) ? confirm_callback : NULL;
	pthread_mutex_unlock(&play_area_lock);
	if (cb != NULL) {
		cb();
	}
	return ok;
}

void
u_play_area_set_pointer(const struct xrt_vec3 *point)
{
	pthread_mutex_lock(&play_area_lock);
	has_pointer = editing && point != NULL;
	if (has_pointer) {
		pointer = *point;
	}
	pthread_mutex_unlock(&play_area_lock);
}

void
u_play_area_refresh_live_scan(bool has_floor, float floor_y, const struct u_play_area_polygon *candidate)
{
	pthread_mutex_lock(&play_area_lock);
	if (editing && live_scan && !manual_floor && (draft.count == 0 || live_candidate)) {
		floor_ready = has_floor && isfinite(floor_y);
		live_candidate = floor_ready && candidate != NULL;
		if (live_candidate) {
			draft = *candidate;
		} else {
			draft.count = 0;
			if (floor_ready) {
				draft.floor_y = floor_y;
			}
		}
	}
	pthread_mutex_unlock(&play_area_lock);
}

bool
u_play_area_stage_polygon(const struct u_play_area_polygon *polygon)
{
	if (polygon == NULL || !u_play_area_valid(polygon)) {
		return false;
	}
	pthread_mutex_lock(&play_area_lock);
	const bool ok = enabled && !editing;
	if (ok) {
		has_pointer = false;
		draft = *polygon;
		live_scan = false;
		live_candidate = false;
		floor_ready = true;
		manual_floor = false;
		edit_result = U_PLAY_AREA_EDIT_NONE;
		editing = true;
	}
	pthread_mutex_unlock(&play_area_lock);
	return ok;
}

void
u_play_area_invalidate(void)
{
	pthread_mutex_lock(&play_area_lock);
	scan_session[0] = '\0';
	if (editing) {
		edit_result = U_PLAY_AREA_EDIT_TRACKING_LOST;
	}
	reviewing_scan = false;
	confirmed = false;
	editing = false;
	has_pointer = false;
	pthread_mutex_unlock(&play_area_lock);
}

bool
u_play_area_apply_relocalization(float tx, float ty, float tz, float yaw)
{
	if (!isfinite(tx) || !isfinite(ty) || !isfinite(tz) || !isfinite(yaw)) {
		return false;
	}
	pthread_mutex_lock(&play_area_lock);
	bool ok = enabled && !editing && !confirmed && u_play_area_valid(&saved);
	if (ok) {
		const float cy = cosf(yaw);
		const float sy = sinf(yaw);
		struct u_play_area_polygon aligned = saved;
		aligned.floor_y = saved.floor_y + ty;
		for (uint32_t i = 0; i < saved.count && i < U_PLAY_AREA_MAX_POINTS; i++) {
			const float x = saved.points[i].x;
			const float z = saved.points[i].y;
			aligned.points[i].x = cy * x + sy * z + tx;
			aligned.points[i].y = -sy * x + cy * z + tz;
		}
		if (u_play_area_valid(&aligned)) {
			saved = aligned;
			confirmed = true;
		} else {
			ok = false;
		}
	}
	pthread_mutex_unlock(&play_area_lock);
	return ok;
}

void
u_play_area_set_confirm_callback(void (*callback)(void))
{
	pthread_mutex_lock(&play_area_lock);
	confirm_callback = callback;
	pthread_mutex_unlock(&play_area_lock);
}
#endif
