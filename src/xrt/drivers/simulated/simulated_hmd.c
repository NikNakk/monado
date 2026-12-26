// Copyright 2020-2023, Collabora, Ltd.
// Copyright 2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Simulated HMD device.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup drv_simulated
 */

#include "xrt/xrt_device.h"

#include "os/os_time.h"

#include "math/m_api.h"
#include "math/m_mathinclude.h"

#include "util/u_debug.h"
#include "util/u_desktop_pose.h"
#include "util/u_device.h"
#include "util/u_distortion_mesh.h"
#include "util/u_logging.h"
#include "util/u_misc.h"
#include "util/u_pretty_print.h"
#include "util/u_time.h"
#include "util/u_var.h"

#include "simulated_interface.h"

#include <stdio.h>


/*
 *
 * Structs and defines.
 *
 */

/*!
 * A example HMD device.
 *
 * @implements xrt_device
 */
struct simulated_hmd
{
	struct xrt_device base;

	struct xrt_pose pose;
	struct xrt_pose center;
	struct u_var_pose_reset center_reset;

	uint64_t created_ns;
	float diameter_m;

	enum u_logging_level log_level;
	enum simulated_movement movement;
};


/*
 *
 * Functions
 *
 */

static inline struct simulated_hmd *
simulated_hmd(struct xrt_device *xdev)
{
	return (struct simulated_hmd *)xdev;
}

DEBUG_GET_ONCE_LOG_OPTION(simulated_log, "SIMULATED_LOG", U_LOGGING_WARN)
DEBUG_GET_ONCE_BOOL_OPTION(simulated_eye_gaze, "XRT_SIMULATED_EYE_GAZE", false)
DEBUG_GET_ONCE_BOOL_OPTION(simulated_eye_gaze_loss, "XRT_SIMULATED_EYE_GAZE_LOSS", false)
DEBUG_GET_ONCE_NUM_OPTION(view_count, "SIMULATED_VIEW_COUNT", 2)
// Whole (side-by-side) display size, for GPU-load tests at a real headset's pixel count.
DEBUG_GET_ONCE_NUM_OPTION(display_width, "SIMULATED_DISPLAY_WIDTH", 1280)
DEBUG_GET_ONCE_NUM_OPTION(display_height, "SIMULATED_DISPLAY_HEIGHT", 720)
DEBUG_GET_ONCE_NUM_OPTION(rotate_pitch_deg, "SIMULATED_ROTATE_PITCH_DEG", 0)
DEBUG_GET_ONCE_NUM_OPTION(rotate_yaw_deg, "SIMULATED_ROTATE_YAW_DEG", 0)
DEBUG_GET_ONCE_FLOAT_OPTION(rotate_rate, "SIMULATED_ROTATE_RATE", 1.0f)

#define HMD_TRACE(hmd, ...) U_LOG_XDEV_IFL_T(&hmd->base, hmd->log_level, __VA_ARGS__)
#define HMD_DEBUG(hmd, ...) U_LOG_XDEV_IFL_D(&hmd->base, hmd->log_level, __VA_ARGS__)
#define HMD_INFO(hmd, ...) U_LOG_XDEV_IFL_I(&hmd->base, hmd->log_level, __VA_ARGS__)
#define HMD_ERROR(hmd, ...) U_LOG_XDEV_IFL_E(&hmd->base, hmd->log_level, __VA_ARGS__)

static void
simulated_hmd_destroy(struct xrt_device *xdev)
{
	struct simulated_hmd *dh = simulated_hmd(xdev);

	// Remove the variable tracking.
	u_var_remove_root(dh);

	u_device_free(&dh->base);
}

static xrt_result_t
simulated_hmd_get_tracked_pose(struct xrt_device *xdev,
                               enum xrt_input_name name,
                               int64_t at_timestamp_ns,
                               struct xrt_space_relation *out_relation)
{
	struct simulated_hmd *hmd = simulated_hmd(xdev);

	if (name == XRT_INPUT_GENERIC_EYE_GAZE_POSE && hmd->base.supported.eye_gaze) {
		xrt_result_t result =
		    simulated_hmd_get_tracked_pose(xdev, XRT_INPUT_GENERIC_HEAD_POSE, at_timestamp_ns, out_relation);
		const double t = time_ns_to_s(at_timestamp_ns - hmd->created_ns);
		// Optional desktop regression: repeat 300 ms of invalid gaze each
		// second. Head tracking stays valid; only the synthetic eye relation
		// loses validity. The runtime owns its fallback/recovery policy.
		if (debug_get_bool_option_simulated_eye_gaze_loss() && fmod(t, 1.0) >= 0.35 && fmod(t, 1.0) < 0.65) {
			out_relation->relation_flags = 0;
			return result;
		}
		const struct xrt_vec3 up = {0, 1, 0}, right = {1, 0, 0};
		struct xrt_quat yaw, pitch;
		struct xrt_pose gaze = XRT_POSE_IDENTITY;
		math_quat_from_angle_vector(sin(t * 2.0) * 0.35, &up, &yaw);
		math_quat_from_angle_vector(sin(t * 1.3) * 0.20, &right, &pitch);
		math_quat_rotate(&yaw, &pitch, &gaze.orientation);
		struct xrt_pose head = out_relation->pose;
		math_pose_transform(&head, &gaze, &out_relation->pose);
		return result;
	}
	if (name != XRT_INPUT_GENERIC_HEAD_POSE) {
		U_LOG_XDEV_UNSUPPORTED_INPUT(&hmd->base, hmd->log_level, name);
		return XRT_ERROR_POSE_NOT_SUPPORTED;
	}

	const double time_s = time_ns_to_s(at_timestamp_ns - hmd->created_ns);
	const double d = hmd->diameter_m;
	const double d2 = d * 2;
	const double t = 2.0;
	const double t2 = t * 2;
	const double t3 = t * 3;
	const double t4 = t * 4;
	const struct xrt_vec3 up = {0, 1, 0};

	switch (hmd->movement) {
	default:
	case SIMULATED_MOVEMENT_WOBBLE: {
		struct xrt_pose tmp = XRT_POSE_IDENTITY;

		// Wobble time.
		tmp.position.x = sin((time_s / t2) * M_PI) * d2 - d;
		tmp.position.y = sin((time_s / t) * M_PI) * d;
		tmp.orientation.x = sin((time_s / t3) * M_PI) / 64.0f;
		tmp.orientation.y = sin((time_s / t4) * M_PI) / 16.0f;
		tmp.orientation.z = sin((time_s / t4) * M_PI) / 64.0f;
		math_quat_normalize(&tmp.orientation);

		// Transform with center to set it.
		math_pose_transform(&hmd->center, &tmp, &hmd->pose);
	} break;
	case SIMULATED_MOVEMENT_ROTATE: {
		struct xrt_pose tmp = XRT_POSE_IDENTITY;

		// Rotate around the up vector, pitched by SIMULATED_ROTATE_PITCH_DEG (negative
		// looks down). Set on tmp: the transform below writes the whole pose.
		const struct xrt_vec3 right = {1.0f, 0.0f, 0.0f};
		struct xrt_quat yaw, pitch;
		// SIMULATED_ROTATE_RATE scales the turn (0 holds SIMULATED_ROTATE_YAW_DEG).
		math_quat_from_angle_vector((float)(time_s / 4) * debug_get_float_option_rotate_rate() +
		                                (float)debug_get_num_option_rotate_yaw_deg() * (float)M_PI / 180.0f,
		                            &up, &yaw);
		math_quat_from_angle_vector((float)debug_get_num_option_rotate_pitch_deg() * (float)M_PI / 180.0f,
		                            &right, &pitch);
		math_quat_rotate(&yaw, &pitch, &tmp.orientation);

		// Transform with center to set it.
		math_pose_transform(&hmd->center, &tmp, &hmd->pose);
	} break;
	case SIMULATED_MOVEMENT_STATIONARY:
		// Reset pose.
		hmd->pose = hmd->center;
		break;
	case SIMULATED_MOVEMENT_DESKTOP: {
		struct xrt_pose tmp;
		u_desktop_pose_get(&tmp);

		// Transform with center to set it.
		math_pose_transform(&hmd->center, &tmp, &hmd->pose);
	} break;
	}

	out_relation->pose = hmd->pose;
	out_relation->relation_flags = (enum xrt_space_relation_flags)(XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
	                                                               XRT_SPACE_RELATION_POSITION_VALID_BIT |
	                                                               XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT);

	return XRT_SUCCESS;
}

/*!
 * With SIMULATED_DESKTOP the compositor draws a simulated room as passthrough,
 * so advertise support. There are no camera frames to deliver.
 */
static xrt_result_t
simulated_hmd_set_passthrough_sinks(struct xrt_device *xdev, struct xrt_frame_sink *left, struct xrt_frame_sink *right)
{
	(void)xdev;
	(void)left;
	(void)right;
	return XRT_SUCCESS;
}

static xrt_result_t
simulated_eye_feature(struct xrt_device *xdev, enum xrt_device_feature_type type)
{
	return xdev->supported.eye_gaze && type == XRT_DEVICE_FEATURE_EYE_TRACKING ? XRT_SUCCESS
	                                                                           : XRT_ERROR_FEATURE_NOT_SUPPORTED;
}

static xrt_result_t
simulated_update_inputs(struct xrt_device *xdev)
{
	if (xdev->supported.eye_gaze) {
		xdev->inputs[1].active = true;
		xdev->inputs[1].timestamp = os_monotonic_get_ns();
	}
	return XRT_SUCCESS;
}

static xrt_result_t
simulated_ref_space_usage(struct xrt_device *xdev,
                          enum xrt_reference_space_type type,
                          enum xrt_input_name name,
                          bool used)
{
	struct simulated_hmd *hmd = simulated_hmd(xdev);

	struct u_pp_sink_stack_only sink;
	u_pp_delegate_t dg = u_pp_sink_stack_only_init(&sink);

	u_pp(dg, "Ref space ");
	u_pp_xrt_reference_space_type(dg, type);
	u_pp(dg, " is %sused", used ? "" : "not ");

	if (name != 0) {
		u_pp(dg, ", driven by ");
		u_pp_xrt_input_name(dg, name);
		u_pp(dg, ".");
	} else {
		u_pp(dg, ", not controlled by us.");
	}

	HMD_INFO(hmd, "%s", sink.buffer);

	return XRT_SUCCESS;
}

/*
 *
 * 'Exported' functions.
 *
 */

enum u_logging_level
simulated_log_level(void)
{
	return debug_get_log_option_simulated_log();
}

struct xrt_device *
simulated_hmd_create(enum simulated_movement movement, const struct xrt_pose *center)
{
	enum u_device_alloc_flags flags =
	    (enum u_device_alloc_flags)(U_DEVICE_ALLOC_HMD | U_DEVICE_ALLOC_TRACKING_NONE);
	struct simulated_hmd *hmd =
	    U_DEVICE_ALLOCATE(struct simulated_hmd, flags, debug_get_bool_option_simulated_eye_gaze() ? 2 : 1, 0);
	hmd->base.update_inputs = simulated_update_inputs;
	hmd->base.get_tracked_pose = simulated_hmd_get_tracked_pose;
	hmd->base.get_view_poses = u_device_get_view_poses;
	hmd->base.get_visibility_mask = u_device_get_visibility_mask;
	hmd->base.ref_space_usage = simulated_ref_space_usage;
	hmd->base.destroy = simulated_hmd_destroy;
	hmd->base.name = XRT_DEVICE_GENERIC_HMD;
	hmd->base.device_type = XRT_DEVICE_TYPE_HMD;
	hmd->base.supported.ref_space_usage = true;
	hmd->pose.orientation.w = 1.0f; // All other values set to zero.
	hmd->center = *center;
	hmd->created_ns = os_monotonic_get_ns();
	hmd->diameter_m = 0.05f;
	hmd->log_level = simulated_log_level();
	hmd->movement = movement;
	if (movement == SIMULATED_MOVEMENT_DESKTOP) {
		hmd->base.set_passthrough_sinks = simulated_hmd_set_passthrough_sinks;
	}

	hmd->base.hmd->view_count = debug_get_num_option_view_count();
	// Print name.
	snprintf(hmd->base.str, XRT_DEVICE_NAME_LEN, "Simulated HMD");
	snprintf(hmd->base.serial, XRT_DEVICE_NAME_LEN, "Simulated HMD");

	// Setup input.
	hmd->base.inputs[0].name = XRT_INPUT_GENERIC_HEAD_POSE;
	if (debug_get_bool_option_simulated_eye_gaze()) {
		hmd->base.supported.eye_gaze = true;
		hmd->base.inputs[1].name = XRT_INPUT_GENERIC_EYE_GAZE_POSE;
		hmd->base.inputs[1].active = true;
		hmd->base.begin_feature = simulated_eye_feature;
		hmd->base.end_feature = simulated_eye_feature;
	}

	// Setup info.
	bool ret = true;
	struct u_device_simple_info info;
	info.display.w_pixels = (uint32_t)debug_get_num_option_display_width();
	info.display.h_pixels = (uint32_t)debug_get_num_option_display_height();
	info.display.w_meters = 0.13f;
	info.display.h_meters = 0.07f;
	info.lens_horizontal_separation_meters = 0.13f / 2.0f;
	info.lens_vertical_position_meters = 0.07f / 2.0f;

	if (hmd->base.hmd->view_count == 1) {
		info.fov[0] = 120.0f * (M_PI / 180.0f);
		ret = u_device_setup_one_eye(&hmd->base, &info);
	} else if (hmd->base.hmd->view_count == 2) {
		info.fov[0] = 85.0f * (M_PI / 180.0f);
		info.fov[1] = 85.0f * (M_PI / 180.0f);
		ret = u_device_setup_split_side_by_side(&hmd->base, &info);
	} else {
		U_LOG_E("Invalid view count");
		ret = false;
	}
	if (!ret) {
		HMD_ERROR(hmd, "Failed to setup basic device info");
		simulated_hmd_destroy(&hmd->base);
		return NULL;
	}

	// Setup variable tracker.
	u_var_add_root(hmd, "Simulated HMD", true);
	u_var_add_pose(hmd, &hmd->pose, "pose");
	u_var_pose_reset_init(&hmd->center_reset, &hmd->center);
	u_var_add_pose_reset(hmd, &hmd->center_reset, "center");
	u_var_add_f32(hmd, &hmd->diameter_m, "diameter_m");
	u_var_add_log_level(hmd, &hmd->log_level, "log_level");

	// Distortion information, fills in xdev->compute_distortion().
	u_distortion_mesh_set_none(&hmd->base);

	return &hmd->base;
}
