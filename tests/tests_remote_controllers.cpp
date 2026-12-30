// Copyright 2026, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Tests which controllers the remote driver simulates. REMOTE_CONTROLLERS is read once, so CTest runs this
 *        once per mode.
 */

#include "catch_amalgamated.hpp"

#include "remote/r_interface.h"

#include "xrt/xrt_device.h"
#include "xrt/xrt_system.h"

#include "app/b_system_context.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

namespace {

struct Frame
{
	r_remote_data devices;
	xrt_pose aim[2];
};

std::string
write_temp(const void *data, size_t size)
{
	char path[] = "/tmp/monado-remote-controllers-XXXXXX";
	int fd = mkstemp(path);
	REQUIRE(fd >= 0);
	REQUIRE(write(fd, data, size) == (ssize_t)size);
	close(fd);
	return path;
}

const xrt_input *
find(const xrt_device *xdev, xrt_input_name name)
{
	for (size_t i = 0; i < xdev->input_count; i++) {
		if (xdev->inputs[i].name == name) {
			return &xdev->inputs[i];
		}
	}
	return nullptr;
}

bool
pressed(const xrt_device *xdev, xrt_input_name name)
{
	const xrt_input *input = find(xdev, name);
	REQUIRE(input != nullptr);
	return input->value.boolean;
}

float
pose_x(xrt_device *xdev, xrt_input_name name)
{
	xrt_space_relation relation = {};
	REQUIRE(xrt_device_get_tracked_pose(xdev, name, 1, &relation) == XRT_SUCCESS);
	return relation.pose.position.x;
}

} // namespace

TEST_CASE("Remote controllers present the requested hardware")
{
	const char *mode = getenv("REMOTE_CONTROLLERS");
	const bool sense = mode != nullptr && strcmp(mode, "sense") == 0;

	Frame frame = {};
	frame.devices.header = R_HEADER_VALUE;
	frame.devices.head.center.orientation.w = 1.0f;
	for (r_remote_controller_data *hand : {&frame.devices.left, &frame.devices.right}) {
		hand->active = true;
		hand->pose.orientation.w = 1.0f;
		hand->pose.position.x = 1.0f;
		hand->a_click = true;
		hand->squeeze_value.x = 1.0f;
		hand->trigger_value.x = 0.75f;
		hand->thumbstick_click = true;
	}
	for (xrt_pose &aim : frame.aim) {
		aim.orientation.w = 1.0f;
		aim.position.x = 2.0f;
	}
	const uint32_t cursor = 0;
	const std::string frames_path = write_temp(&frame, sizeof(frame));
	const std::string cursor_path = write_temp(&cursor, sizeof(cursor));
	setenv("REMOTE_REPLAY_FRAMES", frames_path.c_str(), 1);
	setenv("REMOTE_REPLAY_CURSOR", cursor_path.c_str(), 1);

	b_system_context ctx;
	REQUIRE(b_system_context_init(&ctx));
	xrt_system_devices *xsysd = nullptr;
	xrt_result_t xret = r_create_devices(&ctx.base, 0, 2, 64, 64, 0.13f, 0.07f, &xsysd);
	unlink(frames_path.c_str());
	unlink(cursor_path.c_str());
	REQUIRE(xret == XRT_SUCCESS);

	xrt_system_roles roles = XRT_SYSTEM_ROLES_INIT;
	REQUIRE(xrt_system_devices_get_roles(xsysd, &roles) == XRT_SUCCESS);
	xrt_device *left = xsysd->static_xdevs[roles.left];
	xrt_device *right = xsysd->static_xdevs[roles.right];
	REQUIRE(xrt_device_update_inputs(left) == XRT_SUCCESS);
	REQUIRE(xrt_device_update_inputs(right) == XRT_SUCCESS);

	if (sense) {
		for (xrt_device *xdev : {left, right}) {
			CHECK(xdev->name == XRT_DEVICE_PSSENSE);
			CHECK_FALSE(xdev->supported.hand_tracking);
			// As on the real controllers, Index bindings are not offered unless asked for.
			REQUIRE(xdev->binding_profile_count == 2);
			CHECK(xdev->binding_profiles[0].name == XRT_DEVICE_TOUCH_CONTROLLER);
			CHECK(xdev->binding_profiles[1].name == XRT_DEVICE_SIMPLE_CONTROLLER);
			// Every native input a profile refers to has to exist on the device.
			for (size_t p = 0; p < xdev->binding_profile_count; p++) {
				for (size_t i = 0; i < xdev->binding_profiles[p].input_count; i++) {
					CAPTURE(p, i);
					CHECK(find(xdev, xdev->binding_profiles[p].inputs[i].device) != nullptr);
				}
			}
			CHECK(pressed(xdev, XRT_INPUT_PSSENSE_SQUEEZE_CLICK));
			CHECK(pressed(xdev, XRT_INPUT_PSSENSE_THUMBSTICK_CLICK));
			CHECK_FALSE(pressed(xdev, XRT_INPUT_PSSENSE_OPTIONS_CLICK));
			CHECK(find(xdev, XRT_INPUT_PSSENSE_TRIGGER_VALUE)->value.vec1.x == 0.75f);
			CHECK(pose_x(xdev, XRT_INPUT_PSSENSE_GRIP_POSE) == 1.0f);
			CHECK(pose_x(xdev, XRT_INPUT_PSSENSE_AIM_POSE) == 2.0f);
		}
		// Each hand only has its own face buttons.
		CHECK(pressed(left, XRT_INPUT_PSSENSE_SQUARE_CLICK));
		CHECK_FALSE(pressed(left, XRT_INPUT_PSSENSE_CROSS_CLICK));
		CHECK(pressed(right, XRT_INPUT_PSSENSE_CROSS_CLICK));
		CHECK_FALSE(pressed(right, XRT_INPUT_PSSENSE_SQUARE_CLICK));
		CHECK(xsysd->static_roles.hand_tracking.conforming.left == nullptr);
	} else {
		for (xrt_device *xdev : {left, right}) {
			CHECK(xdev->name == XRT_DEVICE_INDEX_CONTROLLER);
			CHECK(xdev->binding_profile_count == 0);
			CHECK(pressed(xdev, XRT_INPUT_INDEX_A_CLICK));
			CHECK(pose_x(xdev, XRT_INPUT_INDEX_GRIP_POSE) == 1.0f);
			CHECK(pose_x(xdev, XRT_INPUT_INDEX_AIM_POSE) == 2.0f);
		}
		CHECK(xsysd->static_roles.hand_tracking.conforming.left == left);
		CHECK(xsysd->static_roles.hand_tracking.conforming.right == right);
	}

	// The hub is a node of the context, which destroys it.
	b_system_context_fini(&ctx);
}
