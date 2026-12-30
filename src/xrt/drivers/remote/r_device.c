// Copyright 2020-2022, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Controller remote driver.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup drv_remote
 */

#include "r_internal.h"

#include "os/os_time.h"

#include "util/u_var.h"
#include "util/u_misc.h"
#include "util/u_debug.h"
#include "util/u_device.h"
#include "util/u_hand_tracking.h"

#include "math/m_api.h"

#include "util/u_hand_simulation.h"

#include "pssense/pssense_bindings.h"

#include <stdio.h>
#include <string.h>


//! Which controllers to simulate: "index" (the default) or "sense".
DEBUG_GET_ONCE_OPTION(remote_controllers, "REMOTE_CONTROLLERS", "index")

//! Indices of the inputs of a simulated Sense controller, in the order of the real driver.
enum r_sense_input_index
{
	R_SENSE_PS_CLICK,
	R_SENSE_SHARE_CLICK,
	R_SENSE_OPTIONS_CLICK,
	R_SENSE_SQUARE_CLICK,
	R_SENSE_SQUARE_TOUCH,
	R_SENSE_TRIANGLE_CLICK,
	R_SENSE_TRIANGLE_TOUCH,
	R_SENSE_CROSS_CLICK,
	R_SENSE_CROSS_TOUCH,
	R_SENSE_CIRCLE_CLICK,
	R_SENSE_CIRCLE_TOUCH,
	R_SENSE_SQUEEZE_CLICK,
	R_SENSE_SQUEEZE_TOUCH,
	R_SENSE_SQUEEZE_PROXIMITY,
	R_SENSE_SQUEEZE_PROXIMITY_FLOAT,
	R_SENSE_TRIGGER_CLICK,
	R_SENSE_TRIGGER_TOUCH,
	R_SENSE_TRIGGER_VALUE,
	R_SENSE_TRIGGER_PROXIMITY,
	R_SENSE_TRIGGER_PROXIMITY_FLOAT,
	R_SENSE_THUMBSTICK,
	R_SENSE_THUMBSTICK_CLICK,
	R_SENSE_THUMBSTICK_TOUCH,
	R_SENSE_GRIP_POSE,
	R_SENSE_AIM_POSE,
	R_SENSE_INPUT_COUNT,
};


/*
 *
 * Functions
 *
 */

static inline struct r_device *
r_device(struct xrt_device *xdev)
{
	return (struct r_device *)xdev;
}

static void
r_device_destroy(struct xrt_device *xdev)
{
	struct r_device *rd = r_device(xdev);

	// Remove the variable tracking.
	u_var_remove_root(rd);

	// Free this device with the helper.
	u_device_free(&rd->base);
}

/*!
 * The packet has no share, options or proximity fields. The first two stay released, and proximity follows touch. Each
 * hand only sets the face buttons it has, as on the real controllers.
 */
static void
r_device_update_sense_inputs(struct r_device *rd, const struct r_remote_controller_data *latest)
{
	struct xrt_input *inputs = rd->base.inputs;
	bool squeezed = latest->squeeze_value.x >= 0.5f;

	inputs[R_SENSE_PS_CLICK].value.boolean = latest->system_click;
	inputs[rd->is_left ? R_SENSE_SQUARE_CLICK : R_SENSE_CROSS_CLICK].value.boolean = latest->a_click;
	inputs[rd->is_left ? R_SENSE_SQUARE_TOUCH : R_SENSE_CROSS_TOUCH].value.boolean = latest->a_touch;
	inputs[rd->is_left ? R_SENSE_TRIANGLE_CLICK : R_SENSE_CIRCLE_CLICK].value.boolean = latest->b_click;
	inputs[rd->is_left ? R_SENSE_TRIANGLE_TOUCH : R_SENSE_CIRCLE_TOUCH].value.boolean = latest->b_touch;
	inputs[R_SENSE_SQUEEZE_CLICK].value.boolean = squeezed;
	inputs[R_SENSE_SQUEEZE_TOUCH].value.boolean = squeezed;
	inputs[R_SENSE_SQUEEZE_PROXIMITY].value.boolean = squeezed;
	inputs[R_SENSE_SQUEEZE_PROXIMITY_FLOAT].value.vec1 = latest->squeeze_value;
	inputs[R_SENSE_TRIGGER_CLICK].value.boolean = latest->trigger_click;
	inputs[R_SENSE_TRIGGER_TOUCH].value.boolean = latest->trigger_touch;
	inputs[R_SENSE_TRIGGER_VALUE].value.vec1 = latest->trigger_value;
	inputs[R_SENSE_TRIGGER_PROXIMITY].value.boolean = latest->trigger_touch;
	inputs[R_SENSE_TRIGGER_PROXIMITY_FLOAT].value.vec1.x = latest->trigger_touch ? 1.0f : 0.0f;
	inputs[R_SENSE_THUMBSTICK].value.vec2 = latest->thumbstick;
	inputs[R_SENSE_THUMBSTICK_CLICK].value.boolean = latest->thumbstick_click;
	inputs[R_SENSE_THUMBSTICK_TOUCH].value.boolean = latest->thumbstick_touch;
}

static xrt_result_t
r_device_update_inputs(struct xrt_device *xdev)
{
	struct r_device *rd = r_device(xdev);
	struct r_hub *r = rd->r;

	uint64_t now = os_monotonic_get_ns();
	const struct r_replay_frame *frame = r_replay_current(r);
	const struct r_remote_data *data = frame ? &frame->devices : &r->latest;
	const struct r_remote_controller_data *latest = rd->is_left ? &data->left : &data->right;

	// TODO: refactor those loops into one
	if (!latest->active) {
		for (uint32_t i = 0; i < xdev->input_count; i++) {
			xdev->inputs[i].active = false;
			xdev->inputs[i].timestamp = now;
			U_ZERO(&xdev->inputs[i].value);
		}
		return XRT_SUCCESS;
	}

	for (uint32_t i = 0; i < xdev->input_count; i++) {
		xdev->inputs[i].active = true;
		xdev->inputs[i].timestamp = now;
	}

	if (rd->is_sense) {
		r_device_update_sense_inputs(rd, latest);
		return XRT_SUCCESS;
	}

	// clang-format off
	xdev->inputs[0].value.boolean  = latest->system_click;
	xdev->inputs[1].value.boolean  = latest->system_touch;
	xdev->inputs[2].value.boolean  = latest->a_click;
	xdev->inputs[3].value.boolean  = latest->a_touch;
	xdev->inputs[4].value.boolean  = latest->b_click;
	xdev->inputs[5].value.boolean  = latest->b_touch;
	xdev->inputs[6].value.vec1     = latest->squeeze_value;
	xdev->inputs[7].value.vec1     = latest->squeeze_force;
	xdev->inputs[8].value.boolean  = latest->trigger_click;
	xdev->inputs[9].value.vec1     = latest->trigger_value;
	xdev->inputs[10].value.boolean = latest->trigger_touch;
	xdev->inputs[11].value.vec2    = latest->thumbstick;
	xdev->inputs[12].value.boolean = latest->thumbstick_click;
	xdev->inputs[13].value.boolean = latest->thumbstick_touch;
	xdev->inputs[14].value.vec2    = latest->trackpad;
	xdev->inputs[15].value.vec1    = latest->trackpad_force;
	xdev->inputs[16].value.boolean = latest->trackpad_touch;
	// clang-format on

	return XRT_SUCCESS;
}

static xrt_result_t
r_device_get_tracked_pose(struct xrt_device *xdev,
                          enum xrt_input_name name,
                          int64_t at_timestamp_ns,
                          struct xrt_space_relation *out_relation)
{
	struct r_device *rd = r_device(xdev);
	struct r_hub *r = rd->r;

	const bool is_aim = name == (rd->is_sense ? XRT_INPUT_PSSENSE_AIM_POSE : XRT_INPUT_INDEX_AIM_POSE);
	const bool is_grip = name == (rd->is_sense ? XRT_INPUT_PSSENSE_GRIP_POSE : XRT_INPUT_INDEX_GRIP_POSE);
	const bool is_palm = !rd->is_sense && name == XRT_INPUT_GENERIC_PALM_POSE;
	if (!is_aim && !is_grip && !is_palm) {
		U_LOG_XDEV_UNSUPPORTED_INPUT(&rd->base, u_log_get_global_level(), name);
		return XRT_ERROR_POSE_NOT_SUPPORTED;
	}

	const struct r_replay_frame *frame = r_replay_current(r);
	const struct r_remote_data *data = frame ? &frame->devices : &r->latest;
	const struct r_remote_controller_data *latest = rd->is_left ? &data->left : &data->right;

	/*
	 * It's easier to reason about angular velocity if it's controlled in
	 * body space, but the angular velocity returned in the relation is in
	 * the base space.
	 */
	math_quat_rotate_derivative(&latest->pose.orientation, &latest->angular_velocity,
	                            &out_relation->angular_velocity);

	out_relation->pose = frame && is_aim ? frame->aim[rd->is_left ? 0 : 1] : latest->pose;
	out_relation->linear_velocity = latest->linear_velocity;

	if (latest->active) {
		out_relation->relation_flags = (enum xrt_space_relation_flags)(
		    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_POSITION_VALID_BIT |
		    XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
		    XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT | XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT);
	} else {
		out_relation->relation_flags = 0;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
r_device_get_hand_tracking(struct xrt_device *xdev,
                           enum xrt_input_name name,
                           int64_t requested_timestamp_ns,
                           struct xrt_hand_joint_set *out_value,
                           int64_t *out_timestamp_ns)
{
	struct r_device *rd = r_device(xdev);
	struct r_hub *r = rd->r;

	if (name != XRT_INPUT_HT_CONFORMING_LEFT && name != XRT_INPUT_HT_CONFORMING_RIGHT) {
		U_LOG_XDEV_UNSUPPORTED_INPUT(&rd->base, u_log_get_global_level(), name);
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}

	const struct r_replay_frame *frame = r_replay_current(r);
	const struct r_remote_data *data = frame ? &frame->devices : &r->latest;
	const struct r_remote_controller_data *latest = rd->is_left ? &data->left : &data->right;

	struct u_hand_tracking_curl_values values = {
	    .little = latest->hand_curl[0],
	    .ring = latest->hand_curl[1],
	    .middle = latest->hand_curl[2],
	    .index = latest->hand_curl[3],
	    .thumb = latest->hand_curl[4],
	};

	// Get the pose of the hand.
	struct xrt_space_relation relation;
	xrt_result_t xret =
	    xrt_device_get_tracked_pose(xdev, XRT_INPUT_INDEX_GRIP_POSE, requested_timestamp_ns, &relation);
	U_LOG_CHK_AND_RET(u_log_get_global_level(), xret, "xrt_device_get_tracked_pose");

	// Simulate the hand.
	enum xrt_hand hand = rd->is_left ? XRT_HAND_LEFT : XRT_HAND_RIGHT;
	u_hand_sim_simulate_for_valve_index_knuckles(&values, hand, &relation, out_value);

	out_value->is_active = latest->hand_tracking_active;

	// This is a lie
	*out_timestamp_ns = requested_timestamp_ns;
	return XRT_SUCCESS;
}

static void
r_device_setup_sense(struct r_device *rd)
{
	rd->base.name = XRT_DEVICE_PSSENSE;

#define SET_INPUT(NAME) (rd->base.inputs[R_SENSE_##NAME].name = XRT_INPUT_PSSENSE_##NAME)
	SET_INPUT(PS_CLICK);
	SET_INPUT(SHARE_CLICK);
	SET_INPUT(OPTIONS_CLICK);
	SET_INPUT(SQUARE_CLICK);
	SET_INPUT(SQUARE_TOUCH);
	SET_INPUT(TRIANGLE_CLICK);
	SET_INPUT(TRIANGLE_TOUCH);
	SET_INPUT(CROSS_CLICK);
	SET_INPUT(CROSS_TOUCH);
	SET_INPUT(CIRCLE_CLICK);
	SET_INPUT(CIRCLE_TOUCH);
	SET_INPUT(SQUEEZE_CLICK);
	SET_INPUT(SQUEEZE_TOUCH);
	SET_INPUT(SQUEEZE_PROXIMITY);
	SET_INPUT(SQUEEZE_PROXIMITY_FLOAT);
	SET_INPUT(TRIGGER_CLICK);
	SET_INPUT(TRIGGER_TOUCH);
	SET_INPUT(TRIGGER_VALUE);
	SET_INPUT(TRIGGER_PROXIMITY);
	SET_INPUT(TRIGGER_PROXIMITY_FLOAT);
	SET_INPUT(THUMBSTICK);
	SET_INPUT(THUMBSTICK_CLICK);
	SET_INPUT(THUMBSTICK_TOUCH);
	SET_INPUT(GRIP_POSE);
	SET_INPUT(AIM_POSE);
#undef SET_INPUT

	rd->base.outputs[0].name = XRT_OUTPUT_NAME_PSSENSE_VIBRATION;

	rd->base.binding_profiles = rd->is_left ? binding_profiles_pssense_left : binding_profiles_pssense_right;
	rd->base.binding_profile_count =
	    ARRAY_SIZE(binding_profiles_pssense_left) - PSSENSE_OPTIONAL_BINDING_PROFILE_COUNT;
}

static void
r_device_setup_index(struct r_device *rd)
{
	rd->base.name = XRT_DEVICE_INDEX_CONTROLLER;
	rd->base.get_hand_tracking = r_device_get_hand_tracking;
	rd->base.supported.hand_tracking = true;

	rd->base.inputs[0].name = XRT_INPUT_INDEX_SYSTEM_CLICK;
	rd->base.inputs[1].name = XRT_INPUT_INDEX_SYSTEM_TOUCH;
	rd->base.inputs[2].name = XRT_INPUT_INDEX_A_CLICK;
	rd->base.inputs[3].name = XRT_INPUT_INDEX_A_TOUCH;
	rd->base.inputs[4].name = XRT_INPUT_INDEX_B_CLICK;
	rd->base.inputs[5].name = XRT_INPUT_INDEX_B_TOUCH;
	rd->base.inputs[6].name = XRT_INPUT_INDEX_SQUEEZE_VALUE;
	rd->base.inputs[7].name = XRT_INPUT_INDEX_SQUEEZE_FORCE;
	rd->base.inputs[8].name = XRT_INPUT_INDEX_TRIGGER_CLICK;
	rd->base.inputs[9].name = XRT_INPUT_INDEX_TRIGGER_VALUE;
	rd->base.inputs[10].name = XRT_INPUT_INDEX_TRIGGER_TOUCH;
	rd->base.inputs[11].name = XRT_INPUT_INDEX_THUMBSTICK;
	rd->base.inputs[12].name = XRT_INPUT_INDEX_THUMBSTICK_CLICK;
	rd->base.inputs[13].name = XRT_INPUT_INDEX_THUMBSTICK_TOUCH;
	rd->base.inputs[14].name = XRT_INPUT_INDEX_TRACKPAD;
	rd->base.inputs[15].name = XRT_INPUT_INDEX_TRACKPAD_FORCE;
	rd->base.inputs[16].name = XRT_INPUT_INDEX_TRACKPAD_TOUCH;
	rd->base.inputs[17].name = XRT_INPUT_INDEX_GRIP_POSE;
	rd->base.inputs[18].name = XRT_INPUT_INDEX_AIM_POSE;
	if (rd->is_left) {
		rd->base.inputs[19].name = XRT_INPUT_HT_CONFORMING_LEFT;
	} else {
		rd->base.inputs[19].name = XRT_INPUT_HT_CONFORMING_RIGHT;
	}
	rd->base.inputs[20].name = XRT_INPUT_GENERIC_PALM_POSE;

	rd->base.outputs[0].name = XRT_OUTPUT_NAME_INDEX_HAPTIC;
}

/*!
 * @public @memberof r_device
 */
struct xrt_device *
r_device_create(struct r_hub *r, bool is_left)
{
	// Allocate.
	const enum u_device_alloc_flags flags = 0;
	const bool is_sense = strcmp(debug_get_option_remote_controllers(), "sense") == 0;
	const uint32_t input_count = is_sense ? R_SENSE_INPUT_COUNT : 21; // 20 + hand tracker
	const uint32_t output_count = 1;
	struct r_device *rd = U_DEVICE_ALLOCATE( //
	    struct r_device, flags, input_count, output_count);

	// Setup the basics.
	u_device_populate_function_pointers(&rd->base, r_device_get_tracked_pose, r_device_destroy);
	rd->base.update_inputs = r_device_update_inputs;
	rd->base.tracking_origin = &r->origin;
	rd->base.supported.orientation_tracking = true;
	rd->base.supported.position_tracking = true;
	rd->r = r;
	rd->is_left = is_left;
	rd->is_sense = is_sense;

	// Print name.
	snprintf(rd->base.str, sizeof(rd->base.str), "Remote %s Controller", is_left ? "Left" : "Right");
	snprintf(rd->base.serial, sizeof(rd->base.str), "Remote %s Controller", is_left ? "Left" : "Right");



	// Inputs and outputs.
	if (is_sense) {
		r_device_setup_sense(rd);
	} else {
		r_device_setup_index(rd);
	}

	if (is_left) {
		rd->base.device_type = XRT_DEVICE_TYPE_LEFT_HAND_CONTROLLER;
	} else {
		rd->base.device_type = XRT_DEVICE_TYPE_RIGHT_HAND_CONTROLLER;
	}

	// Setup variable tracker.
	u_var_add_root(rd, rd->base.str, true);

	return &rd->base;
}
