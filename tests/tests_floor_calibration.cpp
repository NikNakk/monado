// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Automatic floor calibration tests.
 */

#include "xrt/xrt_device.h"
#include "xrt/xrt_space.h"
#include "xrt/xrt_session.h"
#include "xrt/xrt_tracking.h"
#include "math/m_api.h"
#include "os/os_threading.h"
#include "util/u_floor_calibration.h"
#include "util/u_tracking_origin.h"
#include "b_space_overseer.h"
#include "b_system_context.h"

#include "catch_amalgamated.hpp"

#include <cmath>

namespace {

constexpr int64_t kStepNs = 100 * 1000 * 1000;

struct xrt_pose
head_at(float y, float pitch_deg = 0.0f)
{
	struct xrt_pose pose = XRT_POSE_IDENTITY;
	struct xrt_vec3 axis = {1, 0, 0};
	math_quat_from_angle_vector(pitch_deg * (float)M_PI / 180.0f, &axis, &pose.orientation);
	pose.position.y = y;
	return pose;
}

/*!
 * Feed samples every 100 ms; returns the step at which the floor was found, or -1.
 */
int
feed(struct u_floor_calibration &fc, int steps, float *out_floor, struct u_floor_calibration_sample sample)
{
	for (int i = 0; i < steps; i++) {
		sample.timestamp_ns = i * kStepNs;
		if (u_floor_calibration_push(&fc, &sample, out_floor)) {
			return i;
		}
	}
	return -1;
}

} // namespace

TEST_CASE("Floor calibration waits for a worn, tracked, level and steady head")
{
	struct u_floor_calibration fc;
	float floor = 0;
	struct u_floor_calibration_sample sample = {0, true, true, head_at(1.0f)};

	SECTION("steady for a second")
	{
		u_floor_calibration_init(&fc, 1.75f);
		CHECK(feed(fc, 20, &floor, sample) == 10);
		CHECK(floor == Catch::Approx(1.0f - 1.75f));
		// Only once.
		CHECK(feed(fc, 20, &floor, sample) == -1);
	}

	SECTION("not worn, untracked or looking down never calibrates")
	{
		u_floor_calibration_init(&fc, 1.75f);
		struct u_floor_calibration_sample off = sample;
		off.worn = false;
		CHECK(feed(fc, 30, &floor, off) == -1);
		struct u_floor_calibration_sample lost = sample;
		lost.tracked = false;
		CHECK(feed(fc, 30, &floor, lost) == -1);
		struct u_floor_calibration_sample down = sample;
		down.head = head_at(1.0f, -45.0f);
		CHECK(feed(fc, 30, &floor, down) == -1);
		// A slight tilt is still level enough.
		struct u_floor_calibration_sample tilted = sample;
		tilted.head = head_at(1.0f, 15.0f);
		CHECK(feed(fc, 30, &floor, tilted) == 10);
	}

	SECTION("movement restarts the steady window")
	{
		u_floor_calibration_init(&fc, 1.6f);
		int found = -1;
		for (int i = 0; i < 40 && found < 0; i++) {
			// Moves 2 cm at 0.5 s, then holds still.
			struct u_floor_calibration_sample s = sample;
			s.timestamp_ns = i * kStepNs;
			s.head.position.y = i < 5 ? 1.0f : 1.02f;
			if (u_floor_calibration_push(&fc, &s, &floor)) {
				found = i;
			}
		}
		CHECK(found == 15);
		CHECK(floor == Catch::Approx(1.02f - 1.6f));
	}

	SECTION("losing the head restarts the window")
	{
		u_floor_calibration_init(&fc, 1.75f);
		int found = -1;
		for (int i = 0; i < 40 && found < 0; i++) {
			struct u_floor_calibration_sample s = sample;
			s.timestamp_ns = i * kStepNs;
			s.worn = i != 7;
			if (u_floor_calibration_push(&fc, &s, &floor)) {
				found = i;
			}
		}
		CHECK(found == 18);
	}
}

namespace {

struct FakeHead
{
	struct xrt_device base;
	struct xrt_tracking_origin origin;
	struct xrt_input inputs[2];
	struct xrt_pose pose;
	bool worn = true;
	bool tracked = true;
};

xrt_result_t
fake_get_tracked_pose(struct xrt_device *xdev, enum xrt_input_name name, int64_t, struct xrt_space_relation *out)
{
	auto *head = reinterpret_cast<FakeHead *>(xdev);
	*out = XRT_SPACE_RELATION_ZERO;
	if (name != XRT_INPUT_GENERIC_HEAD_POSE) {
		return XRT_ERROR_POSE_NOT_SUPPORTED;
	}
	out->pose = head->pose;
	if (!head->tracked) {
		return XRT_SUCCESS;
	}
	out->relation_flags = (enum xrt_space_relation_flags)(
	    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_POSITION_VALID_BIT |
	    XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT);
	return XRT_SUCCESS;
}

xrt_result_t
fake_update_inputs(struct xrt_device *xdev)
{
	auto *head = reinterpret_cast<FakeHead *>(xdev);
	head->inputs[1].value.boolean = head->worn;
	return XRT_SUCCESS;
}

void
fake_destroy(struct xrt_device *)
{}

xrt_result_t
null_push(struct xrt_session_event_sink *, const union xrt_session_event *)
{
	return XRT_SUCCESS;
}

void
init_fake_head(FakeHead &head)
{
	u_tracking_origin_init(&head.origin, XRT_TRACKING_TYPE_OTHER, "Test head");
	head.inputs[0].active = true;
	head.inputs[0].name = XRT_INPUT_GENERIC_HEAD_POSE;
	head.inputs[1].active = true;
	head.inputs[1].name = XRT_INPUT_GENERIC_HEAD_DETECT;
	head.base.device_type = XRT_DEVICE_TYPE_HMD;
	head.base.tracking_origin = &head.origin;
	head.base.inputs = head.inputs;
	head.base.input_count = 2;
	head.base.supported.orientation_tracking = true;
	head.base.supported.position_tracking = true;
	head.base.supported.presence = true;
	head.base.get_tracked_pose = fake_get_tracked_pose;
	head.base.update_inputs = fake_update_inputs;
	head.base.destroy = fake_destroy;
	head.pose = head_at(0.4f);
}

} // namespace

TEST_CASE("Floor calibration sets the managed STAGE from the head")
{
	FakeHead head = {};
	init_fake_head(head);
	struct xrt_device *xdevs[] = {&head.base};

	struct xrt_session_event_sink sink = {null_push};
	b_system_context bsctx = {};
	REQUIRE(b_system_context_init(&bsctx));
	b_space_overseer *uso = nullptr;
	REQUIRE(b_space_overseer_create(&bsctx.base, &sink, &uso) == XRT_SUCCESS);
	struct xrt_pose local_offset = XRT_POSE_IDENTITY;
	b_space_overseer_legacy_setup(uso, xdevs, 1, &head.base, &local_offset, false, true);
	auto *xso = reinterpret_cast<struct xrt_space_overseer *>(uso);

	struct u_floor_calibration fc;
	u_floor_calibration_init(&fc, 1.75f);

	SECTION("applied once the head is worn and steady")
	{
		head.worn = false;
		for (int i = 0; i < 15; i++) {
			CHECK_FALSE(u_floor_calibration_poll(&fc, xso, &head.base, i * kStepNs));
		}
		head.worn = true;
		bool finished = false;
		for (int i = 15; i < 40 && !finished; i++) {
			finished = u_floor_calibration_poll(&fc, xso, &head.base, i * kStepNs);
		}
		REQUIRE(finished);

		struct xrt_pose stage;
		REQUIRE(xrt_space_overseer_get_reference_space_offset(xso, XRT_SPACE_REFERENCE_TYPE_STAGE, &stage) ==
		        XRT_SUCCESS);
		CHECK(stage.position.y == Catch::Approx(0.4f - 1.75f));
	}

	SECTION("aligned: centred under the head and facing its way")
	{
		fc.align = true;
		// Off-centre, facing -X: 90 degrees about +Y turns -Z into -X.
		struct xrt_vec3 up = {0, 1, 0};
		math_quat_from_angle_vector((float)M_PI / 2.0f, &up, &head.pose.orientation);
		head.pose.position = {0.3f, 0.4f, -0.2f};
		bool finished = false;
		for (int i = 0; i < 40 && !finished; i++) {
			finished = u_floor_calibration_poll(&fc, xso, &head.base, i * kStepNs);
		}
		REQUIRE(finished);

		struct xrt_pose stage;
		REQUIRE(xrt_space_overseer_get_reference_space_offset(xso, XRT_SPACE_REFERENCE_TYPE_STAGE, &stage) ==
		        XRT_SUCCESS);
		// The head in STAGE: at the origin, at eye height, facing -Z.
		struct xrt_pose inverse, in_stage;
		math_pose_invert(&stage, &inverse);
		math_pose_transform(&inverse, &head.pose, &in_stage);
		CHECK(in_stage.position.x == Catch::Approx(0.0f).margin(1e-5));
		CHECK(in_stage.position.y == Catch::Approx(1.75f));
		CHECK(in_stage.position.z == Catch::Approx(0.0f).margin(1e-5));
		struct xrt_vec3 forward = {0, 0, -1}, facing;
		math_quat_rotate_vec3(&in_stage.orientation, &forward, &facing);
		CHECK(facing.x == Catch::Approx(0.0f).margin(1e-5));
		CHECK(facing.z == Catch::Approx(-1.0f));
	}

	SECTION("an explicit calibration is not overridden")
	{
		struct xrt_pose manual = XRT_POSE_IDENTITY;
		manual.position.y = -1.1f;
		REQUIRE(xrt_space_overseer_set_reference_space_offset(xso, XRT_SPACE_REFERENCE_TYPE_STAGE, &manual) ==
		        XRT_SUCCESS);
		bool finished = false;
		for (int i = 0; i < 40 && !finished; i++) {
			finished = u_floor_calibration_poll(&fc, xso, &head.base, i * kStepNs);
		}
		REQUIRE(finished);

		struct xrt_pose stage;
		REQUIRE(xrt_space_overseer_get_reference_space_offset(xso, XRT_SPACE_REFERENCE_TYPE_STAGE, &stage) ==
		        XRT_SUCCESS);
		CHECK(stage.position.y == Catch::Approx(-1.1f));
	}

	b_system_context_fini(&bsctx);
}


TEST_CASE("Stage recenter preserves the floor and updates running spaces")
{
	FakeHead head = {};
	init_fake_head(head);
	struct xrt_device *devices[] = {&head.base};
	struct xrt_session_event_sink sink = {null_push};
	b_system_context bsctx = {};
	REQUIRE(b_system_context_init(&bsctx));
	b_space_overseer *uso = nullptr;
	REQUIRE(b_space_overseer_create(&bsctx.base, &sink, &uso) == XRT_SUCCESS);
	struct xrt_pose identity = XRT_POSE_IDENTITY;
	b_space_overseer_legacy_setup(uso, devices, 1, &head.base, &identity, false, true);
	auto *xso = reinterpret_cast<struct xrt_space_overseer *>(uso);
	struct xrt_pose stage = identity;
	stage.position.y = -1.35f;
	REQUIRE(xrt_space_overseer_set_reference_space_offset(xso, XRT_SPACE_REFERENCE_TYPE_STAGE, &stage) ==
	        XRT_SUCCESS);
	struct xrt_space *local = nullptr, *floor = nullptr;
	REQUIRE(xrt_space_overseer_create_local_space(xso, &local, &floor) == XRT_SUCCESS);
	struct xrt_vec3 up = {0, 1, 0};
	math_quat_from_angle_vector(1.2f, &up, &head.pose.orientation);
	head.pose.position = {2.0f, 0.4f, -3.0f};
	REQUIRE(u_stage_recenter(xso, &head.base, 1, 0.0f) == XRT_SUCCESS);
	REQUIRE(xrt_space_overseer_get_reference_space_offset(xso, XRT_SPACE_REFERENCE_TYPE_STAGE, &stage) ==
	        XRT_SUCCESS);
	CHECK(stage.position.y == Catch::Approx(-1.35f));
	struct xrt_space_relation in_stage;
	REQUIRE(xrt_space_overseer_locate_space(xso, xso->semantic.stage, &identity, 1, xso->semantic.view, &identity,
	                                        &in_stage) == XRT_SUCCESS);
	CHECK(in_stage.pose.position.x == Catch::Approx(0.0f).margin(1e-5));
	CHECK(in_stage.pose.position.z == Catch::Approx(0.0f).margin(1e-5));
	CHECK(in_stage.pose.position.y == Catch::Approx(1.75f));
	CHECK(in_stage.pose.orientation.w == Catch::Approx(1.0f));
	struct xrt_space_relation floor_in_root;
	REQUIRE(xrt_space_overseer_locate_space(xso, xso->semantic.root, &identity, 1, floor, &identity,
	                                        &floor_in_root) == XRT_SUCCESS);
	CHECK(floor_in_root.pose.position.x == Catch::Approx(2.0f));
	CHECK(floor_in_root.pose.position.y == Catch::Approx(-1.35f));
	CHECK(floor_in_root.pose.position.z == Catch::Approx(-3.0f));
	// A later recenter is absolute in root, rather than accumulating an offset.
	head.pose.position.x = 4.0f;
	REQUIRE(u_stage_recenter(xso, &head.base, 2, 0.0f) == XRT_SUCCESS);
	REQUIRE(xrt_space_overseer_get_reference_space_offset(xso, XRT_SPACE_REFERENCE_TYPE_STAGE, &stage) ==
	        XRT_SUCCESS);
	CHECK(stage.position.x == Catch::Approx(4.0f));
	// Refuse an ambiguous heading without moving the stage.
	struct xrt_vec3 right = {1, 0, 0};
	math_quat_from_angle_vector((float)M_PI / 2, &right, &head.pose.orientation);
	CHECK(u_stage_recenter(xso, &head.base, 3, 0.0f) == XRT_ERROR_POSE_NOT_ACTIVE);
	head.tracked = false;
	CHECK(u_stage_recenter(xso, &head.base, 4, 0.0f) == XRT_ERROR_POSE_NOT_ACTIVE);
	xrt_space_reference(&local, nullptr);
	xrt_space_reference(&floor, nullptr);
	b_system_context_fini(&bsctx);
}

TEST_CASE("Stage recenter with an eye height re-measures the floor")
{
	FakeHead head = {};
	init_fake_head(head);
	struct xrt_device *devices[] = {&head.base};
	struct xrt_session_event_sink sink = {null_push};
	b_system_context bsctx = {};
	REQUIRE(b_system_context_init(&bsctx));
	b_space_overseer *uso = nullptr;
	REQUIRE(b_space_overseer_create(&bsctx.base, &sink, &uso) == XRT_SUCCESS);
	struct xrt_pose identity = XRT_POSE_IDENTITY;
	b_space_overseer_legacy_setup(uso, devices, 1, &head.base, &identity, false, true);
	auto *xso = reinterpret_cast<struct xrt_space_overseer *>(uso);
	// Calibrated while seated: the floor is too low.
	struct xrt_pose stage = identity;
	stage.position.y = -1.75f;
	REQUIRE(xrt_space_overseer_set_reference_space_offset(xso, XRT_SPACE_REFERENCE_TYPE_STAGE, &stage) ==
	        XRT_SUCCESS);
	struct xrt_space *local = nullptr, *floor = nullptr;
	REQUIRE(xrt_space_overseer_create_local_space(xso, &local, &floor) == XRT_SUCCESS);
	// Standing: the head is 0.5 m higher in root.
	head.pose.position = {1.0f, 0.5f, 2.0f};
	REQUIRE(u_stage_recenter(xso, &head.base, 1, 1.72f) == XRT_SUCCESS);
	REQUIRE(xrt_space_overseer_get_reference_space_offset(xso, XRT_SPACE_REFERENCE_TYPE_STAGE, &stage) ==
	        XRT_SUCCESS);
	CHECK(stage.position.y == Catch::Approx(0.5f - 1.72f));
	struct xrt_space_relation in_stage;
	REQUIRE(xrt_space_overseer_locate_space(xso, xso->semantic.stage, &identity, 1, xso->semantic.view, &identity,
	                                        &in_stage) == XRT_SUCCESS);
	CHECK(in_stage.pose.position.y == Catch::Approx(1.72f));
	// Running apps' floors follow.
	struct xrt_space_relation floor_in_root;
	REQUIRE(xrt_space_overseer_locate_space(xso, xso->semantic.root, &identity, 1, floor, &identity,
	                                        &floor_in_root) == XRT_SUCCESS);
	CHECK(floor_in_root.pose.position.y == Catch::Approx(0.5f - 1.72f));
	xrt_space_reference(&local, nullptr);
	xrt_space_reference(&floor, nullptr);
	b_system_context_fini(&bsctx);
}

TEST_CASE("Stage recenter long press fires once and resets on release or disconnection")
{
	struct u_stage_recenter_hold hold = {};
	CHECK_FALSE(u_stage_recenter_hold_update(&hold, true, 0, 1000));
	CHECK_FALSE(u_stage_recenter_hold_update(&hold, true, 999, 1000));
	CHECK(u_stage_recenter_hold_update(&hold, true, 1000, 1000));
	CHECK_FALSE(u_stage_recenter_hold_update(&hold, true, 2000, 1000));
	CHECK_FALSE(u_stage_recenter_hold_update(&hold, false, 2001, 1000));
	CHECK_FALSE(u_stage_recenter_hold_update(&hold, true, 3000, 1000));
	CHECK(u_stage_recenter_hold_update(&hold, true, 4000, 1000));
}

namespace {
struct os_mutex *g_probe_lock;
bool g_held_in_update;
bool g_held_in_pose;

bool
probe_held()
{
	if (os_mutex_trylock(g_probe_lock) != 0) {
		return true;
	}
	os_mutex_unlock(g_probe_lock);
	return false;
}
} // namespace

TEST_CASE("Floor calibration holds the input lock only around head input updates")
{
	FakeHead head = {};
	init_fake_head(head);
	head.base.update_inputs = [](struct xrt_device *xdev) {
		g_held_in_update = probe_held();
		return fake_update_inputs(xdev);
	};
	head.base.get_tracked_pose = [](struct xrt_device *xdev, enum xrt_input_name name, int64_t at,
	                                struct xrt_space_relation *out) {
		g_held_in_pose = probe_held();
		return fake_get_tracked_pose(xdev, name, at, out);
	};
	struct xrt_device *xdevs[] = {&head.base};
	struct xrt_session_event_sink sink = {null_push};
	b_system_context bsctx = {};
	REQUIRE(b_system_context_init(&bsctx));
	b_space_overseer *uso = nullptr;
	REQUIRE(b_space_overseer_create(&bsctx.base, &sink, &uso) == XRT_SUCCESS);
	struct xrt_pose identity = XRT_POSE_IDENTITY;
	b_space_overseer_legacy_setup(uso, xdevs, 1, &head.base, &identity, false, true);
	auto *xso = reinterpret_cast<struct xrt_space_overseer *>(uso);

	struct os_mutex lock
	{
	};
	REQUIRE(os_mutex_init(&lock) == 0);
	g_probe_lock = &lock;
	struct u_floor_calibration fc;
	u_floor_calibration_init(&fc, 1.6f);
	fc.input_lock = &lock;
	g_held_in_update = false;
	g_held_in_pose = true;
	CHECK_FALSE(u_floor_calibration_poll(&fc, xso, &head.base, 1));
	CHECK(g_held_in_update);
	CHECK_FALSE(g_held_in_pose);
	CHECK_FALSE(probe_held());

	os_mutex_destroy(&lock);
	g_probe_lock = nullptr;
	b_system_context_fini(&bsctx);
}

TEST_CASE("LOCAL recenter moves shared and per-application local spaces")
{
	FakeHead head = {};
	init_fake_head(head);
	struct xrt_device *devices[] = {&head.base};
	struct xrt_session_event_sink sink = {null_push};
	b_system_context bsctx = {};
	REQUIRE(b_system_context_init(&bsctx));
	b_space_overseer *uso = nullptr;
	REQUIRE(b_space_overseer_create(&bsctx.base, &sink, &uso) == XRT_SUCCESS);
	struct xrt_pose identity = XRT_POSE_IDENTITY;
	b_space_overseer_legacy_setup(uso, devices, 1, &head.base, &identity, false, true);
	auto *xso = reinterpret_cast<struct xrt_space_overseer *>(uso);
	struct xrt_pose stage = identity;
	stage.position.y = -1.35f;
	REQUIRE(xrt_space_overseer_set_reference_space_offset(xso, XRT_SPACE_REFERENCE_TYPE_STAGE, &stage) ==
	        XRT_SUCCESS);

	// Register an application's spaces where the IPC server keeps them.
	REQUIRE(xrt_space_overseer_create_local_space(xso, &xso->localspace[0], &xso->localfloorspace[0]) ==
	        XRT_SUCCESS);
	struct xrt_space_relation before;
	REQUIRE(xrt_space_overseer_locate_space(xso, xso->semantic.root, &identity, 1, xso->localspace[0], &identity,
	                                        &before) == XRT_SUCCESS);

	// The user turns and walks away, then recenters.
	struct xrt_vec3 up = {0, 1, 0};
	math_quat_from_angle_vector(1.2f, &up, &head.pose.orientation);
	head.pose.position = {2.0f, 0.4f, -3.0f};
	REQUIRE(u_stage_recenter(xso, &head.base, 1, 0.0f) == XRT_SUCCESS);
	REQUIRE(xrt_space_overseer_recenter_local_spaces(xso) == XRT_SUCCESS);

	for (struct xrt_space *local : {xso->semantic.local, xso->localspace[0]}) {
		struct xrt_space_relation view;
		REQUIRE(xrt_space_overseer_locate_space(xso, local, &identity, 2, xso->semantic.view, &identity,
		                                        &view) == XRT_SUCCESS);
		CHECK(view.pose.position.x == Catch::Approx(0.0f).margin(1e-5));
		CHECK(view.pose.position.z == Catch::Approx(0.0f).margin(1e-5));
		CHECK(std::fabs(view.pose.orientation.w) == Catch::Approx(1.0f).margin(1e-5));
	}
	// LOCAL keeps its height; the app's floor stays on the stage floor.
	struct xrt_space_relation after, floor_in_root;
	REQUIRE(xrt_space_overseer_locate_space(xso, xso->semantic.root, &identity, 2, xso->localspace[0], &identity,
	                                        &after) == XRT_SUCCESS);
	CHECK(after.pose.position.y == Catch::Approx(before.pose.position.y).margin(1e-5));
	REQUIRE(xrt_space_overseer_locate_space(xso, xso->semantic.root, &identity, 2, xso->localfloorspace[0],
	                                        &identity, &floor_in_root) == XRT_SUCCESS);
	CHECK(floor_in_root.pose.position.x == Catch::Approx(2.0f).margin(1e-5));
	CHECK(floor_in_root.pose.position.y == Catch::Approx(-1.35f).margin(1e-5));
	CHECK(floor_in_root.pose.position.z == Catch::Approx(-3.0f).margin(1e-5));

	b_system_context_fini(&bsctx);
}
