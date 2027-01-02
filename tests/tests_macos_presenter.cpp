// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#include "xrt/xrt_config_have.h"
#include "../src/xrt/compositor/main/comp_macos_presenter.h"
#include "../src/xrt/drivers/psvr2/psvr2_function_button.h"
#include "util/u_frame.h"
#include "util/u_play_area.h"
#include "util/u_room_scan_capture.h"
#include "util/u_room_scan_live.h"
#include "util/u_sense_cal_control.h"
#include "catch_amalgamated.hpp"
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

TEST_CASE("PS VR2 passthrough requires a deliberate double press", "[macos][presenter]")
{
	constexpr int64_t ms = 1000000;
	psvr2_function_button_gesture button{};
	psvr2_function_button_press(&button, 100 * ms);
	psvr2_function_button_press(&button, 109 * ms);
	CHECK(button.toggle_count == 0);
	psvr2_function_button_press(&button, 300 * ms);
	CHECK(button.toggle_count == 1);
	psvr2_function_button_press(&button, 500 * ms);
	psvr2_function_button_press(&button, 1000 * ms);
	CHECK(button.toggle_count == 1);
	psvr2_function_button_press(&button, 1450 * ms);
	CHECK(button.toggle_count == 2);
}

TEST_CASE("macOS presenter selection is explicit and defaults to WSI", "[macos][presenter]")
{
	comp_macos_presenter mode = COMP_MACOS_PRESENTER_WSI_ADAPTIVE;
	CHECK(comp_macos_presenter_parse(nullptr, &mode));
	CHECK(mode == COMP_MACOS_PRESENTER_WSI);
	CHECK(comp_macos_presenter_parse("native", &mode));
	CHECK(mode == COMP_MACOS_PRESENTER_NATIVE);
	CHECK(comp_macos_presenter_parse("wsi", &mode));
	CHECK(mode == COMP_MACOS_PRESENTER_WSI);
	CHECK(comp_macos_presenter_parse("wsi-adaptive", &mode));
	CHECK(mode == COMP_MACOS_PRESENTER_WSI_ADAPTIVE);
	for (auto value : {"", "WSI", "wsi ", "adaptive", "wsi-generic", "0", "1"}) {
		mode = COMP_MACOS_PRESENTER_NATIVE;
		CAPTURE(value);
		CHECK_FALSE(comp_macos_presenter_parse(value, &mode));
		CHECK(mode == COMP_MACOS_PRESENTER_WSI);
	}
}

#ifdef __APPLE__
TEST_CASE("macOS presenter runtime reads the selector once", "[macos][presenter-runtime]")
{
	const char *value = std::getenv("XRT_MACOS_PRESENTER");
	std::string saved = value ? value : "";
	bool was_set = value != nullptr;
	comp_macos_presenter expected;
	(void)comp_macos_presenter_parse(value, &expected);
	CHECK(comp_macos_presenter_get() == expected);
	CHECK(comp_macos_presenter_is_wsi() == (expected != COMP_MACOS_PRESENTER_NATIVE));
	setenv("XRT_MACOS_PRESENTER", expected == COMP_MACOS_PRESENTER_NATIVE ? "wsi" : "native", 1);
	CHECK(comp_macos_presenter_get() == expected);
	if (was_set)
		setenv("XRT_MACOS_PRESENTER", saved.c_str(), 1);
	else
		unsetenv("XRT_MACOS_PRESENTER");
}
#endif


TEST_CASE("The room perimeter supports concave outlines and rejects crossings", "[macos][play-area]")
{
	u_play_area_polygon outline{};
	outline.count = 6;
	outline.points[0] = {0, 0};
	outline.points[1] = {3, 0};
	outline.points[2] = {3, 1};
	outline.points[3] = {1, 1};
	outline.points[4] = {1, 3};
	outline.points[5] = {0, 3};
	CHECK(u_play_area_valid(&outline));
	CHECK(u_play_area_distance(&outline, {0.5f, 0.5f}) == 0.5f);
	CHECK(u_play_area_distance(&outline, {2, 2}) == -1.0f);
	CHECK(u_play_area_distance(&outline, {1, 2}) == 0.0f);
	std::swap(outline.points[1], outline.points[4]);
	CHECK_FALSE(u_play_area_valid(&outline));
	outline.points[1] = outline.points[0];
	CHECK_FALSE(u_play_area_valid(&outline));
}

TEST_CASE("Room scan keyframe capture gates motion, drains frames and protects prior sessions", "[macos][room-scan]")
{
	char tmpl[] = "/tmp/monado_room_scan_test_XXXXXX";
	char *parent = mkdtemp(tmpl);
	REQUIRE(parent != nullptr);
	const std::string dir = std::string(parent) + "/capture";

	u_room_scan_capture cap{};
	u_room_scan_capture_init(&cap, dir.c_str(), 4);
	REQUIRE(cap.writer != nullptr);

	u_room_scan_capture other{};
	u_room_scan_capture_init(&other, dir.c_str(), 4);
	REQUIRE(other.writer == nullptr);

	xrt_space_relation rel{};
	rel.relation_flags = static_cast<xrt_space_relation_flags>(
	    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
	    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
	    XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT);
	rel.pose.orientation = {0, 0, 0, 1};
	rel.pose.position = {0, 1.6f, 0};

	xrt_frame *left = nullptr, *right = nullptr;
	u_frame_create_one_off(XRT_FORMAT_L8, 8, 8, &left);
	u_frame_create_one_off(XRT_FORMAT_L8, 8, 8, &right);
	REQUIRE(left != nullptr);
	REQUIRE(right != nullptr);
	left->data[0] = 42;
	left->timestamp = right->timestamp = 1000000000LL;

	rel.angular_velocity = {0, 2.0f, 0};
	CHECK_FALSE(u_room_scan_capture_enqueue(&cap, left, right, &rel, true, 0.0f));
	rel.angular_velocity = {0, 0.1f, 0};
	bool queued = false;
	for (int i = 0; i < 100 && !queued; i++) {
		queued = u_room_scan_capture_enqueue(&cap, left, right, &rel, true, 0.0f);
		if (!queued) {
			usleep(1000);
		}
	}
	REQUIRE(queued);
	CHECK(cap.queued_count == 1);
	xrt_frame_reference(&left, nullptr);
	xrt_frame_reference(&right, nullptr);

	rel.pose.position.x = 0.05f;
	CHECK_FALSE(u_room_scan_capture_should_record(&cap, 1500000000LL, &rel));
	rel.pose.position.x = 0.25f;
	CHECK(u_room_scan_capture_should_record(&cap, 1500000000LL, &rel));

	u_room_scan_capture_destroy(&cap);
	u_room_scan_capture_init(&other, dir.c_str(), 4);
	CHECK(other.writer == nullptr);

	const std::string manifest_path = dir + "/keyframes.jsonl";
	struct stat st{};
	REQUIRE(stat(manifest_path.c_str(), &st) == 0);
	CHECK((st.st_mode & 0777) == 0600);
	std::ifstream manifest(manifest_path);
	std::string line;
	REQUIRE(std::getline(manifest, line));
	CHECK(line.find(cap.session_id) != std::string::npos);
	CHECK_FALSE(std::getline(manifest, line));
	std::ifstream left_file(dir + "/kf_0000_left.raw", std::ios::binary);
	CHECK(left_file.get() == 42);

	unlink((dir + "/kf_0000_left.raw").c_str());
	unlink((dir + "/kf_0000_right.raw").c_str());
	unlink(manifest_path.c_str());
	rmdir(dir.c_str());
	rmdir(parent);
}

// The play-area state machine is macOS-only (see u_play_area.h).
#ifdef XRT_OS_OSX
TEST_CASE("A live scan preview saves its polygon only on confirmation", "[macos][play-area][room-scan]")
{
	char tmpl[] = "/tmp/monado_scan_preview_test_XXXXXX";
	const char *dir = mkdtemp(tmpl);
	REQUIRE(dir != nullptr);
	const std::string saved_path = std::string(dir) + "/saved.txt";
	const std::string candidate_path = std::string(dir) + "/" U_ROOM_SCAN_CANDIDATE_NAME;
	const char *old_outline = "4 0\n-1 -1\n1 -1\n1 1\n-1 1\n";
	const char *new_outline = "4 0\n-2 -2\n2 -2\n2 2\n-2 2\n";
	const char *id = "0123456789abcdef0123456789abcdef";
	std::ofstream(saved_path) << old_outline;
	std::ofstream(candidate_path) << "room-scan-v1 " << id << "\n" << new_outline;

	const char *override_path = getenv("XRT_MACOS_PLAY_AREA_FILE");
	const std::string original_path = override_path != nullptr ? override_path : "";
	REQUIRE(setenv("XRT_MACOS_PLAY_AREA_FILE", saved_path.c_str(), 1) == 0);
	u_play_area_enable();
	u_play_area_set_scan_session(dir, "11111111111111111111111111111111");
	CHECK_FALSE(u_play_area_update(U_PLAY_AREA_REVIEW_SCAN, {}));

	u_play_area_set_scan_session(dir, id);
	REQUIRE(u_play_area_update(U_PLAY_AREA_REVIEW_SCAN, {}));
	u_play_area_view view{};
	u_play_area_snapshot(&view);
	CHECK(view.editing);
	CHECK(view.polygon.points[0].x == -2.0f);
	CHECK(u_play_area_update(U_PLAY_AREA_CANCEL, {}));
	u_play_area_snapshot(&view);
	CHECK(view.polygon.points[0].x == -1.0f);
	std::ifstream saved_before(saved_path);
	CHECK(std::string(std::istreambuf_iterator<char>(saved_before), {}) == old_outline);

	REQUIRE(u_play_area_update(U_PLAY_AREA_REVIEW_SCAN, {}));
	CHECK(u_play_area_update(U_PLAY_AREA_CONFIRM, {}));
	std::ifstream saved_after(saved_path);
	CHECK(std::string(std::istreambuf_iterator<char>(saved_after), {}) == new_outline);
	REQUIRE(u_play_area_update(U_PLAY_AREA_REVIEW_SCAN, {}));
	CHECK(u_play_area_update(U_PLAY_AREA_CANCEL, {}));
	u_play_area_snapshot(&view);
	CHECK(view.confirmed); // A previous save is still valid.
	CHECK(view.edit_result == U_PLAY_AREA_EDIT_CANCELLED);
	u_play_area_invalidate();
	CHECK_FALSE(u_play_area_update(U_PLAY_AREA_REVIEW_SCAN, {}));

	if (override_path != nullptr) {
		setenv("XRT_MACOS_PLAY_AREA_FILE", original_path.c_str(), 1);
	} else {
		unsetenv("XRT_MACOS_PLAY_AREA_FILE");
	}
	unlink(candidate_path.c_str());
	unlink(saved_path.c_str());
	rmdir(dir);
}
#endif // XRT_OS_OSX

TEST_CASE("Live stereo room scanner produces world-space triangles on a background thread", "[macos][room-scan-live]")
{
	u_passthrough_calibration cal{};
	for (int i = 0; i < 2; ++i) {
		cal.cameras[i].fx = 112.0;
		cal.cameras[i].fy = 112.0;
		cal.cameras[i].cx = 128.0;
		cal.cameras[i].cy = 127.0;
		cal.cameras[i].head_from_camera.orientation = {0, 0, 0, 1};
		cal.cameras[i].head_from_camera.position = {i == 0 ? -0.07f : 0.07f, 0.0f, 0.0f};
	}
	u_room_scan_live *live = u_room_scan_live_create(&cal, 256, 254, false);
#ifndef XRT_HAVE_OPENCV
	CHECK(live == nullptr);
	SKIP("The room scanner needs OpenCV");
#endif
	REQUIRE(live != nullptr);
	CHECK_FALSE(u_room_scan_live_is_enabled(live));
	u_room_scan_live_set_active(live);
	CHECK(u_room_scan_live_available());

	u_room_scan_live_status status{};
	REQUIRE(u_room_scan_live_control_active(U_ROOM_SCAN_START, &status, nullptr));
	CHECK(status.active);

	xrt_frame *left = nullptr;
	xrt_frame *right = nullptr;
	u_frame_create_one_off(XRT_FORMAT_L8, 256, 254, &left);
	u_frame_create_one_off(XRT_FORMAT_L8, 256, 254, &right);
	REQUIRE(left != nullptr);
	REQUIRE(right != nullptr);

	constexpr double plane_depth = 1.65;
	auto render = [&](double head_x) {
		xrt_frame *frames[] = {left, right};
		for (int eye = 0; eye < 2; ++eye) {
			const auto &cam = cal.cameras[eye];
			for (uint32_t y = 0; y < 254; ++y) {
				for (uint32_t x = 0; x < 256; ++x) {
					const double dx = (static_cast<double>(x) - cam.cx) / cam.fx;
					const double dy = (static_cast<double>(y) - cam.cy) / cam.fy;
					const double theta = std::hypot(dx, dy);
					const double scale =
					    theta > 0.0 ? plane_depth * std::tan(theta) / theta : plane_depth;
					const double u = head_x + cam.head_from_camera.position.x + dx * scale;
					const double v = dy * scale;
					frames[eye]->data[y * frames[eye]->stride + x] = static_cast<uint8_t>(
					    128 + 42 * std::sin(75 * u + 29 * v) * std::cos(61 * v) +
					    39 * std::cos(37 * u - 105 * v) + 25 * std::sin(81 * (u + v)));
				}
			}
		}
	};
	render(0.0);
	left->timestamp = right->timestamp = 1000000000LL;

	xrt_space_relation rel{};
	rel.relation_flags = static_cast<xrt_space_relation_flags>(
	    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
	    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT);
	rel.pose.orientation = {0, 0, 0, 1};
	rel.pose.position = {0.0f, 1.6f, 0.0f};

	auto wait_for_frames = [&](uint32_t frames) {
		u_room_scan_live_mesh mesh{};
		for (int i = 0; i < 200; ++i) {
			u_room_scan_live_snapshot(live, &mesh);
			if (mesh.keyframes_fused >= frames) {
				break;
			}
			usleep(5000);
		}
		REQUIRE(mesh.keyframes_fused == frames);
		return mesh;
	};

	REQUIRE(u_room_scan_live_enqueue(live, left, right, &rel));
	auto mesh = wait_for_frames(1);
	CHECK(mesh.triangle_count > 0); // A first keyframe already shows a preview.
	CHECK_FALSE(mesh.has_floor_y);

	left->timestamp = right->timestamp = 1250000000LL;
	rel.pose.position.x = 0.11f;
	render(rel.pose.position.x);
	REQUIRE(u_room_scan_live_enqueue(live, left, right, &rel));
	mesh = wait_for_frames(2);
	REQUIRE(mesh.triangle_count > 0);
	CHECK_FALSE(mesh.has_floor_y); // The stereo pair shows a wall.
	bool has_sloped_triangle = false;
	for (uint32_t i = 0; i < mesh.triangle_count; ++i) {
		const auto &tri = mesh.triangles[i];
		const auto [a, b, c] = tri.v;
		has_sloped_triangle |= a.x != b.x && a.y != c.y && (a.z != b.z || a.z != c.z);
	}
	CHECK(has_sloped_triangle); // A voxel face would have a constant coordinate.

	REQUIRE(u_room_scan_live_control_active(U_ROOM_SCAN_STOP, &status, nullptr));
	CHECK_FALSE(status.active);
	CHECK(status.triangle_count == 0);
	REQUIRE(u_room_scan_live_control_active(U_ROOM_SCAN_START, &status, nullptr));
	CHECK(status.keyframes_fused == 0);
	REQUIRE(u_room_scan_live_enqueue(live, left, right, &rel)); // Same pose/timestamp as the previous session.
	// Fusion restarted, so only this keyframe counts.
	mesh = wait_for_frames(1);
	CHECK_FALSE(mesh.has_floor_y);

	// Tilt the stereo pair down through 90 degrees to observe the same plane as a floor.
	REQUIRE(u_room_scan_live_control_active(U_ROOM_SCAN_STOP, &status, nullptr));
	REQUIRE(u_room_scan_live_control_active(U_ROOM_SCAN_START, &status, nullptr));
	rel.pose.orientation = {-0.70710678f, 0.0f, 0.0f, 0.70710678f};
	rel.pose.position.y = plane_depth;
	for (uint32_t i = 0; i < 6; ++i) {
		rel.pose.position.x = 0.12f * i;
		render(rel.pose.position.x);
		left->timestamp = right->timestamp = 1000000000LL + i * 250000000LL;
		REQUIRE(u_room_scan_live_enqueue(live, left, right, &rel));
		mesh = wait_for_frames(i + 1);
	}
	CHECK(mesh.has_floor_y);
	CHECK(mesh.floor_y == Catch::Approx(0.0f).margin(0.06f));
	xrt_frame_reference(&left, nullptr);
	xrt_frame_reference(&right, nullptr);
	u_room_scan_live_destroy(&live);
	CHECK(live == nullptr);
	CHECK_FALSE(u_room_scan_live_available());
}

#ifdef XRT_OS_OSX
TEST_CASE("Live draft floor update, direct polygon staging, and Sense cal IPC control", "[macos][play-area][sense-cal]")
{
	u_play_area_enable();
	u_play_area_polygon poly{};
	poly.floor_y = -1.62f;
	poly.count = 4;
	poly.points[0] = {-1.0f, -1.0f};
	poly.points[1] = {1.0f, -1.0f};
	poly.points[2] = {1.0f, 1.0f};
	poly.points[3] = {-1.0f, 1.0f};
	REQUIRE(u_play_area_stage_polygon(&poly));
	u_play_area_view view{};
	u_play_area_snapshot(&view);
	CHECK(view.editing);
	CHECK(view.polygon.count == 4);
	CHECK(view.polygon.floor_y == Catch::Approx(-1.62f));
	CHECK(u_play_area_update(U_PLAY_AREA_CANCEL, {}));

	REQUIRE(u_play_area_update(U_PLAY_AREA_BEGIN_SCAN, {0.0f, -1.50f, 0.0f}));
	u_play_area_snapshot(&view);
	CHECK(view.editing);
	CHECK_FALSE(view.floor_ready);
	CHECK(view.polygon.floor_y == Catch::Approx(-1.50f));
	CHECK_FALSE(u_play_area_update(U_PLAY_AREA_CONFIRM, {}));
	CHECK_FALSE(u_play_area_update(U_PLAY_AREA_ADD, {-1.0f, 0.0f, -1.0f}));
	u_play_area_refresh_live_scan(true, -1.62f, &poly);
	u_play_area_snapshot(&view);
	CHECK(view.floor_ready);
	CHECK(view.polygon.count == 4);
	u_play_area_refresh_live_scan(false, 0.0f, NULL);
	u_play_area_snapshot(&view);
	CHECK_FALSE(view.floor_ready);
	CHECK(view.polygon.count == 0);
	u_play_area_refresh_live_scan(true, -1.62f, &poly);
	REQUIRE(u_play_area_update(U_PLAY_AREA_SET_FLOOR_FROM_CONTROLLER, {0.0f, -1.68f, 0.0f}));
	u_play_area_refresh_live_scan(true, -1.62f, &poly);
	u_play_area_snapshot(&view);
	CHECK(view.floor_ready);
	CHECK(view.polygon.floor_y == Catch::Approx(-1.68f));
	CHECK(view.polygon.count == 0);
	CHECK(u_play_area_update(U_PLAY_AREA_ADD, {-1.0f, 0.0f, -1.0f}));
	CHECK(u_play_area_update(U_PLAY_AREA_CANCEL, {}));
	u_play_area_snapshot(&view);
	CHECK(view.edit_result == U_PLAY_AREA_EDIT_CANCELLED);
	REQUIRE(u_play_area_update(U_PLAY_AREA_BEGIN_SCAN, {0.0f, -1.50f, 0.0f}));
	u_play_area_invalidate();
	u_play_area_snapshot(&view);
	CHECK(view.edit_result == U_PLAY_AREA_EDIT_TRACKING_LOST);
	CHECK_FALSE(view.editing);

	char tmpl[] = "/tmp/monado_sense_cal_test_XXXXXX";
	char *dir = mkdtemp(tmpl);
	REQUIRE(dir != nullptr);
	std::string dump_path = std::string(dir) + "/obs.jsonl";
	const char *orig_env = getenv("PSVR2_SENSE_CAL_DUMP");
	std::string orig = orig_env ? orig_env : "";
	REQUIRE(setenv("PSVR2_SENSE_CAL_DUMP", dump_path.c_str(), 1) == 0);

	u_sense_cal_status sc{};
	REQUIRE(u_sense_cal_control(U_SENSE_CAL_START, &sc));
	CHECK(sc.active);
	CHECK(u_sense_cal_is_active());
	const uint32_t delta[4] = {4, 5, 0, 3};
	const char *sample_line = "{\"frame\":0,\"observations\":[]}\n";
	u_sense_cal_write_line(sample_line, strlen(sample_line), delta);
	REQUIRE(u_sense_cal_control(U_SENSE_CAL_STATUS, &sc));
	CHECK(sc.frames == 1);
	CHECK(sc.cam_obs[0] == 4);
	CHECK(sc.cam_obs[1] == 5);
	CHECK(sc.cam_obs[2] == 0);
	CHECK(sc.cam_obs[3] == 3);
	REQUIRE(u_sense_cal_control(U_SENSE_CAL_STOP, &sc));
	CHECK_FALSE(sc.active);

	struct stat st{};
	REQUIRE(stat(dump_path.c_str(), &st) == 0);
	CHECK((st.st_mode & 0777) == 0600);
	unlink(dump_path.c_str());
	rmdir(dir);
	if (orig_env != nullptr) {
		setenv("PSVR2_SENSE_CAL_DUMP", orig.c_str(), 1);
	} else {
		unsetenv("PSVR2_SENSE_CAL_DUMP");
	}
}
#endif // XRT_OS_OSX
