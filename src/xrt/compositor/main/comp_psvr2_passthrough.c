// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#include "main/comp_psvr2_passthrough.h"
#include "main/comp_compositor.h"
#include "util/u_debug.h"
#include "util/u_file.h"
#include "util/u_passthrough_calibration.h"
#include "util/u_play_area.h"
#include "util/u_play_area_reloc.h"
#include "util/u_room_scan_capture.h"
#include "util/u_room_scan_live.h"
#include "util/u_frame_share.h"
#include "util/u_time.h"
#include "math/m_api.h"
#include "os/os_time.h"
#include <pthread.h>
#include <stdatomic.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PSVR2_PASSTHROUGH_WIDTH 1024
#define PSVR2_PASSTHROUGH_HEIGHT 1016
#define PSVR2_PASSTHROUGH_MAP_SIZE 512
DEBUG_GET_ONCE_BOOL_OPTION(macos_passthrough_rotation, "XRT_MACOS_PASSTHROUGH_ROTATION", true)
DEBUG_GET_ONCE_NUM_OPTION(macos_passthrough_fov_deg, "XRT_MACOS_PASSTHROUGH_FOV_DEG", 150)
DEBUG_GET_ONCE_NUM_OPTION(macos_passthrough_convergence_milli, "XRT_MACOS_PASSTHROUGH_CONVERGENCE_MILLI", 100)
//! Experimental fixed mapping depth from each eye in millimetres; 0 keeps the rotation-only mapping at infinity.
DEBUG_GET_ONCE_NUM_OPTION(macos_passthrough_depth_mm, "XRT_MACOS_PASSTHROUGH_DEPTH_MM", 0)
DEBUG_GET_ONCE_NUM_OPTION(macos_passthrough_brightness_percent, "XRT_MACOS_PASSTHROUGH_BRIGHTNESS_PERCENT", 160)
DEBUG_GET_ONCE_NUM_OPTION(macos_room_scan_max_keyframes, "XRT_MACOS_ROOM_SCAN_MAX_KEYFRAMES", 60)
DEBUG_GET_ONCE_BOOL_OPTION(macos_room_scan_live, "XRT_MACOS_ROOM_SCAN_LIVE", false)

struct psvr2_passthrough_sink
{
	struct xrt_frame_sink base;
	struct comp_psvr2_passthrough *pt;
	uint32_t eye;
};
struct comp_psvr2_passthrough
{
	struct comp_compositor *c;
	bool is_service;
	float *maps[2];
	struct psvr2_passthrough_sink passthrough_sinks[2];
	struct xrt_frame *passthrough_frames[2];
	int64_t passthrough_uploaded_timestamp[2];
	struct u_passthrough_calibration passthrough_calibration;
	bool passthrough_rotation_enabled;
	struct xrt_quat passthrough_capture_orientation[2];
	bool passthrough_capture_valid[2];
	bool passthrough_rotation_active;
	bool passthrough_rotation_status_logged;
	pthread_mutex_t passthrough_mutex;
	atomic_bool passthrough_shutdown;
	bool passthrough_sinks_attached;
	bool passthrough_demand_active;
	bool passthrough_demand_initialized;
	struct u_room_scan_capture room_scan_capture;
	struct u_room_scan_live *room_scan_live;
	struct u_play_area_reloc *play_area_reloc;
	int64_t room_scan_last_seen_ns;
	int64_t room_scan_live_last_seen_ns;
};

static void
psvr2_passthrough_sink_push_frame(struct xrt_frame_sink *sink, struct xrt_frame *frame)
{
	struct psvr2_passthrough_sink *pts = container_of(sink, struct psvr2_passthrough_sink, base);
	struct comp_psvr2_passthrough *pt = pts->pt;

	if (atomic_load_explicit(&pt->passthrough_shutdown, memory_order_acquire)) {
		return;
	}
	if (frame == NULL || frame->format != XRT_FORMAT_BC4 || frame->width != PSVR2_PASSTHROUGH_WIDTH ||
	    frame->height != PSVR2_PASSTHROUGH_HEIGHT) {
		return;
	}

	struct xrt_frame *reloc_f0 = NULL;
	struct xrt_frame *reloc_f1 = NULL;
	pthread_mutex_lock(&pt->passthrough_mutex);
	if (!atomic_load_explicit(&pt->passthrough_shutdown, memory_order_acquire)) {
		xrt_frame_reference(&pt->passthrough_frames[pts->eye], frame);
		if (pts->eye == 1 && pt->play_area_reloc != NULL && pt->passthrough_frames[0] != NULL &&
		    pt->passthrough_frames[1] != NULL) {
			xrt_frame_reference(&reloc_f0, pt->passthrough_frames[0]);
			xrt_frame_reference(&reloc_f1, pt->passthrough_frames[1]);
		}
	}
	pthread_mutex_unlock(&pt->passthrough_mutex);

	if (reloc_f0 != NULL && reloc_f1 != NULL) {
		struct u_play_area_view pa = {0};
		u_play_area_snapshot(&pa);
		struct xrt_space_relation head_relation = {0};
		if (pt->c->xdev != NULL) {
			xrt_device_get_tracked_pose(pt->c->xdev, XRT_INPUT_GENERIC_HEAD_POSE, reloc_f0->timestamp,
			                            &head_relation);
		}
		(void)u_play_area_reloc_enqueue(pt->play_area_reloc, reloc_f0, reloc_f1, &head_relation, pa.editing);
		xrt_frame_reference(&reloc_f0, NULL);
		xrt_frame_reference(&reloc_f1, NULL);
	}

	// In the service: also pass the frame to clients compositing in-process.
	u_passthrough_share_push(pts->eye, frame);
}

static bool
psvr2_passthrough_create_uv_maps(struct comp_psvr2_passthrough *pt)
{
	struct xrt_device *xdev = pt->c->xdev;
	if (xdev == NULL || xdev->compute_distortion == NULL) {
		return false;
	}

	struct u_passthrough_calibration calibration = {0};
	bool calibrated = false;
	const char *calibration_path = getenv("XRT_MACOS_PASSTHROUGH_CALIBRATION");
	bool automatic = calibration_path == NULL;
	char default_path[4096] = {0};
	if (automatic && xdev->name == XRT_DEVICE_PSVR2) {
		int size = u_file_get_path_in_config_dir("psvr2/passthrough.json", default_path, sizeof(default_path));
		if (size > 0 && (size_t)size < sizeof(default_path)) {
			calibration_path = default_path;
		}
	}
	if (calibration_path != NULL && calibration_path[0] != '\0') {
		char *json = u_file_read_content_from_path(calibration_path, NULL);
		calibrated = xdev->name == XRT_DEVICE_PSVR2 &&
		             (automatic ? u_passthrough_calibration_parse_default(json, xdev->serial, &calibration)
		                        : u_passthrough_calibration_parse(json, xdev->serial, &calibration));
		bool report_failure = !automatic || json != NULL;
		free(json);
		if (calibrated) {
			COMP_INFO(pt->c, "Experimental calibrated passthrough: %s (rotation only)", calibration_path);
		} else if (report_failure) {
			COMP_WARN(pt->c,
			          "Invalid/unreadable passthrough calibration or headset mismatch: %s; using "
			          "approximate mapping",
			          calibration_path);
		}
	}

	pt->passthrough_calibration = calibration;
	pt->passthrough_rotation_enabled = calibrated && debug_get_bool_option_macos_passthrough_rotation();
	if (debug_get_bool_option_macos_passthrough_rotation() && !calibrated && !automatic) {
		COMP_WARN(pt->c, "Passthrough rotation requires a valid calibrated mapping; using static view");
	}

	/* Eye positions in head space for the fixed-depth mapping. The IPD is the headset's value at map creation;
	 * later dial changes are not followed. */
	double depth_m = 0;
	struct xrt_vec3 eye_positions[2] = {{-0.0315f, 0, 0}, {0.0315f, 0, 0}};
	long depth_mm = debug_get_num_option_macos_passthrough_depth_mm();
	if (calibrated && depth_mm > 0) {
		depth_m = (double)(depth_mm < 200 ? 200 : depth_mm > 100000 ? 100000 : depth_mm) / 1000.0;
		struct xrt_vec3 eye_relation = {0.063f, 0, 0};
		struct xrt_space_relation head = XRT_SPACE_RELATION_ZERO;
		struct xrt_fov fovs[XRT_MAX_VIEWS] = XRT_STRUCT_INIT;
		struct xrt_pose poses[XRT_MAX_VIEWS] = XRT_STRUCT_INIT;
		if (xrt_device_get_view_poses(xdev, &eye_relation, os_monotonic_get_ns(), XRT_VIEW_TYPE_STEREO, 2,
		                              &head, fovs, poses) == XRT_SUCCESS) {
			eye_positions[0] = poses[0].position;
			eye_positions[1] = poses[1].position;
		}
		COMP_INFO(pt->c, "Experimental passthrough mapping depth %.2f m (eyes at x %.4f/%.4f m)", depth_m,
		          eye_positions[0].x, eye_positions[1].x);
	} else if (depth_mm > 0) {
		COMP_WARN(pt->c, "XRT_MACOS_PASSTHROUGH_DEPTH_MM requires a valid calibration; ignored");
	}

	const float fx = 0.3585564f;
	const float fy = 0.3762281f;
	const float camera_width_ratio = 1016.0f / 1024.0f;
	float fov_deg = (float)debug_get_num_option_macos_passthrough_fov_deg();
	float convergence = (float)debug_get_num_option_macos_passthrough_convergence_milli() / 1000.0f;
	if (fov_deg < 90.0f)
		fov_deg = 90.0f;
	if (fov_deg > 190.0f)
		fov_deg = 190.0f;
	const float fov_rad = fov_deg * 3.14159265358979323846f / 180.0f;

	size_t count = (size_t)PSVR2_PASSTHROUGH_MAP_SIZE * PSVR2_PASSTHROUGH_MAP_SIZE;
	float *map = calloc(count * 4, sizeof(float));
	if (map == NULL) {
		return false;
	}

	for (uint32_t eye = 0; eye < 2; eye++) {
		const float cx = eye == 0 ? 0.6603788f : 0.3396213f;
		const float shift = eye == 0 ? convergence : -convergence;

		for (uint32_t y = 0; y < PSVR2_PASSTHROUGH_MAP_SIZE; y++) {
			float v = ((float)y + 0.5f) / (float)PSVR2_PASSTHROUGH_MAP_SIZE;
			for (uint32_t x = 0; x < PSVR2_PASSTHROUGH_MAP_SIZE; x++) {
				float u = ((float)x + 0.5f) / (float)PSVR2_PASSTHROUGH_MAP_SIZE;
				struct xrt_uv_triplet distortion = {0};
				size_t index = ((size_t)y * PSVR2_PASSTHROUGH_MAP_SIZE + x) * 4;

				if (xrt_device_compute_distortion(xdev, eye, u, v, &distortion) != XRT_SUCCESS) {
					map[index + 0] = -1.0f;
					map[index + 1] = -1.0f;
					map[index + 2] = NAN;
					map[index + 3] = NAN;
					continue;
				}

				/* Recover the green-channel tangent ray from the existing
				 * PS VR2 optical distortion mapping, then apply GAV's proven
				 * equidistant camera model. */
				float tan_x = (distortion.g.x - cx) / fx;
				float tan_y_down = (distortion.g.y - 0.5f) / fy;
				// Keep optical rays alongside the static UVs for GPU rotation.
				map[index + 2] = tan_x;
				map[index + 3] = tan_y_down;
				if (calibrated) {
					/* PS VR2 view orientations are identity relative to the head. At infinity,
					 * eye/camera translations do not affect the ray; at a fixed depth the stored
					 * ray becomes the camera-centred direction to that point, which GPU rotation
					 * then uses unchanged (its translation is taken at the display pose). */
					struct xrt_vec3 eye_ray = {tan_x, -tan_y_down, -1.0f};
					struct xrt_vec3 head_ray;
					struct xrt_vec2 uv;
					if (!u_passthrough_calibration_depth_ray(&calibration.cameras[eye],
					                                         &eye_positions[eye], &eye_ray, depth_m,
					                                         &head_ray)) {
						map[index + 0] = -1.0f;
						map[index + 1] = -1.0f;
						map[index + 2] = NAN;
						map[index + 3] = NAN;
						continue;
					}
					map[index + 2] = head_ray.x;
					map[index + 3] = -head_ray.y;
					if (u_passthrough_calibration_project(&calibration.cameras[eye], &head_ray,
					                                      &uv)) {
						map[index + 0] = uv.x;
						map[index + 1] = uv.y;
					} else {
						map[index + 0] = -1.0f;
						map[index + 1] = -1.0f;
					}
					continue;
				}
				float len = sqrtf(tan_x * tan_x + tan_y_down * tan_y_down + 1.0f);
				float dir_x = tan_x / len;
				float dir_y = -tan_y_down / len;
				float neg_dir_z = 1.0f / len;
				float theta = acosf(fmaxf(-1.0f, fminf(1.0f, neg_dir_z)));
				float radius = theta / fov_rad;
				float xy_len = sqrtf(dir_x * dir_x + dir_y * dir_y);

				if (radius > 0.5f || xy_len < 1e-7f) {
					if (radius <= 0.5f && xy_len < 1e-7f) {
						map[index + 0] = (0.5f + shift) * camera_width_ratio;
						map[index + 1] = 0.5f;
					} else {
						map[index + 0] = -1.0f;
						map[index + 1] = -1.0f;
					}
					continue;
				}

				float cam_u = (0.5f + radius * (dir_x / xy_len) + shift) * camera_width_ratio;
				float cam_v = 0.5f - radius * (dir_y / xy_len);
				if (cam_u < 0.0f || cam_u > 1.0f || cam_v < 0.0f || cam_v > 1.0f) {
					map[index + 0] = -1.0f;
					map[index + 1] = -1.0f;
				} else {
					map[index + 0] = cam_u;
					map[index + 1] = cam_v;
				}
			}
		}

		pt->maps[eye] = malloc(count * 4 * sizeof(float));
		if (pt->maps[eye] == NULL) {
			free(map);
			return false;
		}
		memcpy(pt->maps[eye], map, count * 4 * sizeof(float));
	}

	free(map);
	return true;
}

struct comp_psvr2_passthrough *
comp_psvr2_passthrough_create(struct comp_compositor *c, bool is_service)
{
	struct xrt_device *head = c->xdev;
	if (head == NULL || head->set_passthrough_sinks == NULL || head->compute_distortion == NULL) {
		return NULL;
	}
	struct comp_psvr2_passthrough *pt = calloc(1, sizeof(*pt));
	if (pt == NULL)
		return NULL;
	pt->c = c;
	pt->is_service = is_service;
	if (pthread_mutex_init(&pt->passthrough_mutex, NULL) != 0) {
		free(pt);
		return NULL;
	}
	atomic_init(&pt->passthrough_shutdown, false);
	if (!psvr2_passthrough_create_uv_maps(pt))
		goto fail;
	for (uint32_t eye = 0; eye < 2; eye++) {
		pt->passthrough_sinks[eye].base.push_frame = psvr2_passthrough_sink_push_frame;
		pt->passthrough_sinks[eye].pt = pt;
		pt->passthrough_sinks[eye].eye = eye;
	}
	if (head->set_passthrough_sinks(head, &pt->passthrough_sinks[0].base, &pt->passthrough_sinks[1].base) !=
	    XRT_SUCCESS)
		goto fail;
	pt->passthrough_sinks_attached = true;
	if (is_service) {
		u_passthrough_share_set_source_available(true);
		const char *scan_dir = getenv("XRT_MACOS_ROOM_SCAN_DIR");
		if (scan_dir != NULL && scan_dir[0] != '\0') {
			long max_kf = debug_get_num_option_macos_room_scan_max_keyframes();
			u_room_scan_capture_init(&pt->room_scan_capture, scan_dir, max_kf > 0 ? (uint32_t)max_kf : 60);
			if (pt->room_scan_capture.writer != NULL) {
#ifdef XRT_OS_OSX
				u_play_area_set_scan_session(pt->room_scan_capture.dir, pt->room_scan_capture.session_id);
#endif
				COMP_INFO(pt->c, "Opt-in room-scan stereo keyframe capture enabled: %s (max %u)",
				          pt->room_scan_capture.dir, pt->room_scan_capture.max_keyframes);
			}
		}
		if (pt->passthrough_calibration.cameras[0].fx > 0.0) {
			const bool start_live = debug_get_bool_option_macos_room_scan_live();
			pt->room_scan_live = u_room_scan_live_create(
			    &pt->passthrough_calibration, PSVR2_PASSTHROUGH_WIDTH, PSVR2_PASSTHROUGH_HEIGHT,
			    start_live);
			if (pt->room_scan_live != NULL) {
				u_room_scan_live_set_active(pt->room_scan_live);
				if (start_live) {
					COMP_INFO(pt->c, "Opt-in live stereo room-mesh scanner enabled");
				}
			}
			if (u_play_area_enabled()) {
				pt->play_area_reloc = u_play_area_reloc_create(
				    &pt->passthrough_calibration, PSVR2_PASSTHROUGH_WIDTH, PSVR2_PASSTHROUGH_HEIGHT);
			}
		}
	}
	comp_psvr2_passthrough_set_active(pt, false);
	return pt;
fail:
	comp_psvr2_passthrough_destroy(&pt);
	return NULL;
}

const float *
comp_psvr2_passthrough_map(struct comp_psvr2_passthrough *pt, uint32_t eye)
{
	return eye < 2 ? pt->maps[eye] : NULL;
}

void
comp_psvr2_passthrough_sample_release(struct comp_psvr2_passthrough_sample *sample)
{
	for (uint32_t eye = 0; eye < 2; eye++)
		xrt_frame_reference(&sample->frames[eye], NULL);
}

void
comp_psvr2_passthrough_set_active(struct comp_psvr2_passthrough *pt, bool active)
{
	if (pt == NULL || !pt->passthrough_sinks_attached) {
		return;
	}
	const bool effective = active || (pt->room_scan_capture.writer != NULL) ||
	                       (pt->room_scan_live != NULL && u_room_scan_live_is_enabled(pt->room_scan_live)) ||
	                       u_play_area_reloc_needs_camera(pt->play_area_reloc,
	                                                      active || pt->c->passthrough_has_application_layers);
	if (pt->passthrough_demand_initialized && pt->passthrough_demand_active == effective) {
		return;
	}
	pt->passthrough_demand_initialized = true;
	pt->passthrough_demand_active = effective;
	struct xrt_device *xdev = pt->c->xdev;
	if (xdev != NULL && xdev->set_passthrough_active != NULL) {
		(void)xdev->set_passthrough_active(xdev, effective);
	}
}

bool
comp_psvr2_passthrough_sample(struct comp_psvr2_passthrough *pt,
                              const struct xrt_quat *display_orientation,
                              bool has_app,
                              struct comp_psvr2_passthrough_sample *sample)
{
	memset(sample, 0, sizeof(*sample));
	pthread_mutex_lock(&pt->passthrough_mutex);
	for (uint32_t eye = 0; eye < 2; eye++)
		xrt_frame_reference(&sample->frames[eye], pt->passthrough_frames[eye]);
	pthread_mutex_unlock(&pt->passthrough_mutex);
	if (sample->frames[0] == NULL || sample->frames[1] == NULL) {
		comp_psvr2_passthrough_sample_release(sample);
		return false;
	}
	if (pt->room_scan_capture.writer != NULL &&
	    pt->room_scan_capture.queued_count < pt->room_scan_capture.max_keyframes &&
	    sample->frames[0]->timestamp != pt->room_scan_last_seen_ns) {
		pt->room_scan_last_seen_ns = sample->frames[0]->timestamp;
		struct xrt_space_relation relation = XRT_SPACE_RELATION_ZERO;
		struct xrt_device *head = pt->c->xdev;
		if (xrt_device_get_tracked_pose(head, XRT_INPUT_GENERIC_HEAD_POSE, sample->frames[0]->timestamp,
		                                &relation) == XRT_SUCCESS) {
			bool scan_session_valid = true;
			bool has_floor_y = false;
			float floor_y = 0.0f;
#ifdef XRT_OS_OSX
			if (u_play_area_enabled()) {
				struct u_play_area_view view;
				u_play_area_snapshot(&view);
				scan_session_valid = view.scan_session_active;
				if (view.editing || view.confirmed) {
					has_floor_y = true;
					floor_y = view.polygon.floor_y;
				}
			}
#endif
			if (scan_session_valid) {
				u_room_scan_capture_enqueue(&pt->room_scan_capture, sample->frames[0], sample->frames[1],
				                            &relation, has_floor_y, floor_y);
			}
		}
	}
	if (pt->room_scan_live != NULL && sample->frames[0]->timestamp != pt->room_scan_live_last_seen_ns) {
		pt->room_scan_live_last_seen_ns = sample->frames[0]->timestamp;
		struct xrt_space_relation relation = XRT_SPACE_RELATION_ZERO;
		struct xrt_device *head = pt->c->xdev;
		if (xrt_device_get_tracked_pose(head, XRT_INPUT_GENERIC_HEAD_POSE, sample->frames[0]->timestamp,
		                                &relation) == XRT_SUCCESS) {
			(void)u_room_scan_live_enqueue(pt->room_scan_live, sample->frames[0], sample->frames[1],
			                               &relation);
		}
	}
	for (uint32_t eye = 0; eye < 2; eye++) {
		struct xrt_frame *frame = sample->frames[eye];
		if (frame->timestamp != pt->passthrough_uploaded_timestamp[eye]) {
			pt->passthrough_uploaded_timestamp[eye] = frame->timestamp;
			pt->passthrough_capture_valid[eye] = false;
			if (pt->passthrough_rotation_enabled &&
			    u_passthrough_calibration_frame_is_fresh(frame->timestamp, frame->source_timestamp,
			                                             os_monotonic_get_ns())) {
				struct xrt_space_relation relation = {0};
				struct xrt_device *head = pt->c->xdev;
				const enum xrt_space_relation_flags flags = XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
				                                            XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT;
				if (xrt_device_get_tracked_pose(head, XRT_INPUT_GENERIC_HEAD_POSE, frame->timestamp,
				                                &relation) == XRT_SUCCESS &&
				    (relation.relation_flags & flags) == flags &&
				    math_quat_validate(&relation.pose.orientation)) {
					pt->passthrough_capture_orientation[eye] = relation.pose.orientation;
					pt->passthrough_capture_valid[eye] = true;
				}
			}
		}
	}
	struct render_camera_params *params = &sample->params;
	params->brightness = (float)debug_get_num_option_macos_passthrough_brightness_percent() / 100.0f;
	params->has_app = has_app;
	params->map_size = PSVR2_PASSTHROUGH_MAP_SIZE;
	bool rotate = pt->passthrough_rotation_enabled && display_orientation != NULL;
	int64_t now_ns = os_monotonic_get_ns();
	for (uint32_t eye = 0; rotate && eye < 2; eye++) {
		const struct u_passthrough_camera *camera = &pt->passthrough_calibration.cameras[eye];
		struct xrt_quat camera_from_display;
		rotate = pt->passthrough_capture_valid[eye] && now_ns >= pt->passthrough_uploaded_timestamp[eye] &&
		         now_ns - pt->passthrough_uploaded_timestamp[eye] < 250 * U_TIME_1MS_IN_NS &&
		         u_passthrough_calibration_rotation(camera, &pt->passthrough_capture_orientation[eye],
		                                            display_orientation, &camera_from_display);
		if (!rotate) {
			break;
		}
		params->cameras[eye].intrinsics[0] = (float)camera->fx;
		params->cameras[eye].intrinsics[1] = (float)camera->fy;
		params->cameras[eye].intrinsics[2] = (float)camera->cx;
		params->cameras[eye].intrinsics[3] = (float)camera->cy;
		for (uint32_t k = 0; k < 4; k++) {
			params->cameras[eye].k[k] = (float)camera->k[k];
		}
		for (uint32_t axis = 0; axis < 3; axis++) {
			struct xrt_vec3 basis = {0}, column;
			if (axis == 0)
				basis.x = 1;
			if (axis == 1)
				basis.y = 1;
			if (axis == 2)
				basis.z = 1;
			math_quat_rotate_vec3(&camera_from_display, &basis, &column);
			params->cameras[eye].rows[0][axis] = column.x;
			params->cameras[eye].rows[1][axis] = column.y;
			params->cameras[eye].rows[2][axis] = column.z;
		}
	}
	params->mode = rotate ? RENDER_CAMERA_MODE_ROTATE : RENDER_CAMERA_MODE_STATIC;
	if (pt->passthrough_rotation_enabled &&
	    (!pt->passthrough_rotation_status_logged || rotate != pt->passthrough_rotation_active)) {
		COMP_INFO(pt->c, "Passthrough rotation %s (requires fresh camera/header clock and tracked poses)",
		          rotate ? "active" : "unavailable; using static mapping");
		pt->passthrough_rotation_active = rotate;
		pt->passthrough_rotation_status_logged = true;
	}

	return true;
}
static void
comp_psvr2_passthrough_stop(struct comp_psvr2_passthrough *pt)
{
	if (pt == NULL) {
		return;
	}
	atomic_store_explicit(&pt->passthrough_shutdown, true, memory_order_release);
	struct xrt_device *xdev = pt->c->xdev;
	if (pt->passthrough_sinks_attached && xdev != NULL && xdev->set_passthrough_active != NULL) {
		(void)xdev->set_passthrough_active(xdev, false);
		pt->passthrough_demand_active = false;
	}
	if (pt->passthrough_sinks_attached && xdev != NULL && xdev->set_passthrough_sinks != NULL) {
		(void)xdev->set_passthrough_sinks(xdev, NULL, NULL);
		pt->passthrough_sinks_attached = false;
		if (pt->is_service) {
			u_passthrough_share_set_source_available(false);
		}
	}
}

void
comp_psvr2_passthrough_destroy(struct comp_psvr2_passthrough **ptr)
{
	struct comp_psvr2_passthrough *pt = *ptr;
	if (pt == NULL)
		return;
	comp_psvr2_passthrough_stop(pt);
#ifdef XRT_OS_OSX
	if (pt->room_scan_capture.writer != NULL) {
		u_play_area_clear_scan_session(pt->room_scan_capture.session_id);
	}
#endif
	u_room_scan_capture_destroy(&pt->room_scan_capture);
	u_room_scan_live_destroy(&pt->room_scan_live);
	u_play_area_reloc_destroy(&pt->play_area_reloc);
	for (uint32_t eye = 0; eye < 2; eye++) {
		xrt_frame_reference(&pt->passthrough_frames[eye], NULL);
		free(pt->maps[eye]);
	}
	pthread_mutex_destroy(&pt->passthrough_mutex);
	free(pt);
	*ptr = NULL;
}
