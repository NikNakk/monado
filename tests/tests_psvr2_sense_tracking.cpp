// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0

#include "catch_amalgamated.hpp"
#include "target_psvr2_sense_tracking.h"
#include "xrt/xrt_device.h"
#include "math/m_api.h"
#include "psvr2/psvr2.h"
#include "hid/h_hid.h"

#include <future>
#include <thread>
#include <chrono>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

using Catch::Approx;

namespace {
std::string
calibration(bool duplicate = false, bool extrinsic = true, const char *fx = "300")
{
	std::string json = R"({"format":"psvr2-mode4-constellation-calibration-v1","runtime_usable":false,"cameras":[)";
	for (int i = 0; i < 4; ++i) {
		if (i)
			json += ",";
		json +=
		    "{\"camera\":" + std::to_string(duplicate ? 0 : i) +
		    R"(,"calibration":{"model":"fisheye_equidistant4","resolution":{"width":512,"height":508},"intrinsics":{"fx":)" +
		    fx +
		    R"(,"fy":300,"cx":256,"cy":254},"distortion":{"k1":0,"k2":0,"k3":0,"k4":0}},"pose_in_tracking_origin_xrt":{"position":{"x":0,"y":0,"z":0},"orientation":{"x":0,"y":0,"z":0,"w":1}}})";
	}
	json += "]";
	if (extrinsic)
		json +=
		    R"(,"head_from_camera0_xrt":{"position":{"x":0.04,"y":0,"z":-0.1},"orientation":{"x":0,"y":0,"z":0,"w":1}})";
	return json + "}";
}

struct CalibrationFile
{
	std::filesystem::path path = std::filesystem::temp_directory_path() / "monado-sense-calibration-test.json";
	explicit CalibrationFile(const std::string &json)
	{
		std::ofstream(path) << json;
	}
	~CalibrationFile()
	{
		std::filesystem::remove(path);
	}
};

bool
load(const std::string &json, t_constellation_tracker_params &params, xrt_pose &pose, bool &have)
{
	CalibrationFile file(json);
	return psvr2_constellation_load_calibration(file.path.c_str(), &params, &pose, &have);
}
} // namespace

TEST_CASE("Sense calibration validates the four-camera experimental rig")
{
	t_constellation_tracker_params params{};
	xrt_pose pose{};
	bool have = false;
	REQUIRE(load(calibration(), params, pose, have));
	REQUIRE(params.num_mosaics == 1);
	REQUIRE(params.mosaics[0].num_cameras == 4);
	REQUIRE(have);
	REQUIRE(pose.position.x == Approx(0.04));
	REQUIRE(params.mosaics[0].cameras[2].calibration.distortion_model == T_DISTORTION_FISHEYE_KB4);
	REQUIRE_FALSE(load(calibration(true), params, pose, have));
	REQUIRE_FALSE(load(calibration(false, true, "-1"), params, pose, have));
	REQUIRE_FALSE(load(calibration(false, true, "1e999"), params, pose, have));
	REQUIRE_FALSE(load("{}", params, pose, have));
	REQUIRE_FALSE(load("bad JSON", params, pose, have));
	REQUIRE(load(calibration(false, false), params, pose, have));
	REQUIRE_FALSE(have);
	REQUIRE(pose.orientation.w == 1.0f);
}

TEST_CASE("The installed starting calibration is valid and is used without a file of the headset's own")
{
	namespace fs = std::filesystem;
	t_constellation_tracker_params params{};
	xrt_pose pose{};
	bool have = false;
	REQUIRE(psvr2_constellation_load_calibration(SENSE_STARTING_CALIBRATION, &params, &pose, &have));
	REQUIRE(have);

	// Lay the test out like an install: <prefix>/tests/<this program> and <prefix>/share/monado/psvr2.
	const fs::path installed = SENSE_TEST_PREFIX "/share/monado/psvr2/sense_nominal_calibration.json";
	const fs::path home = fs::temp_directory_path() / "monado-sense-calibration-home";
	fs::remove_all(home);
	fs::create_directories(home);
	const char *old_home = getenv("HOME");
	const std::string saved_home = old_home != nullptr ? old_home : "";
	const char *old_config = getenv("XDG_CONFIG_HOME");
	const std::string saved_config = old_config != nullptr ? old_config : "";
	setenv("HOME", home.c_str(), 1);
	unsetenv("XDG_CONFIG_HOME");

	char path[4096] = {0};
	fs::remove(installed);
	const bool without = psvr2_sense_tracking_find_calibration(path, sizeof(path));
	fs::create_directories(installed.parent_path());
	fs::copy_file(SENSE_STARTING_CALIBRATION, installed);
	const bool with = psvr2_sense_tracking_find_calibration(path, sizeof(path));
	const bool same = with && fs::equivalent(path, installed);

	setenv("HOME", saved_home.c_str(), 1);
	if (old_config != nullptr) {
		setenv("XDG_CONFIG_HOME", saved_config.c_str(), 1);
	}
	fs::remove(installed);
	fs::remove_all(home);
	REQUIRE_FALSE(without);
	REQUIRE(same);
}

TEST_CASE("Sense camera origin composes the head pose and preserves validity")
{
	xrt_device head{};
	head.get_tracked_pose = [](xrt_device *, xrt_input_name, int64_t, xrt_space_relation *out) {
		*out = XRT_SPACE_RELATION_ZERO;
		out->pose = XRT_POSE_IDENTITY;
		out->pose.position = {1.0f, 2.0f, 3.0f};
		out->relation_flags = static_cast<xrt_space_relation_flags>(XRT_SPACE_RELATION_POSITION_VALID_BIT |
		                                                            XRT_SPACE_RELATION_ORIENTATION_VALID_BIT);
		return XRT_SUCCESS;
	};
	psvr2_head_tracking_origin origin{};
	psvr2_head_tracking_origin_init(&origin, &head);
	origin.head_from_camera0.position = {0.04f, 0.0f, -0.1f};
	xrt_space_relation relation{};
	origin.base.get_tracked_pose(&origin.base, 123, &relation);
	REQUIRE(relation.pose.position.x == Approx(1.04));
	REQUIRE(relation.pose.position.z == Approx(2.9));
	REQUIRE((relation.relation_flags & XRT_SPACE_RELATION_POSITION_VALID_BIT) != 0);
	head.get_tracked_pose = [](xrt_device *, xrt_input_name, int64_t, xrt_space_relation *) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	};
	origin.base.get_tracked_pose(&origin.base, 123, &relation);
	REQUIRE(relation.relation_flags == 0);
}

TEST_CASE("Sense camera sinks reject replacement and drain before detaching")
{
	struct psvr2_hmd head
	{
	};
	std::snprintf(head.base.str, sizeof(head.base.str), "PS VR2 test");
	os_mutex_init(&head.data_lock);
	xrt_frame_sink sink{};
	xrt_frame_sink *sinks[4] = {&sink, &sink, &sink, &sink};
	REQUIRE(psvr2_set_camera_frame_sinks(&head.base, sinks));
	CHECK_FALSE(psvr2_set_camera_frame_sinks(&head.base, sinks));
	head.camera_frame_pushes_in_flight = 1;
	auto detached =
	    std::async(std::launch::async, [&] { return psvr2_set_camera_frame_sinks(&head.base, nullptr); });
	bool cleared = false;
	for (int i = 0; i < 500 && !cleared; ++i) {
		os_mutex_lock(&head.data_lock);
		cleared = head.camera_frame_sinks[0] == nullptr;
		os_mutex_unlock(&head.data_lock);
		if (!cleared)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	CHECK(cleared);
	CHECK(detached.wait_for(std::chrono::milliseconds(10)) == std::future_status::timeout);
	os_mutex_lock(&head.data_lock);
	head.camera_frame_pushes_in_flight = 0;
	os_mutex_unlock(&head.data_lock);
	CHECK(detached.get());
	CHECK(psvr2_set_camera_frame_sinks(&head.base, sinks));
	CHECK(psvr2_set_camera_frame_sinks(&head.base, nullptr));
	auto hook = [](void *) {};
	CHECK(psvr2_set_teardown_hook(&head.base, hook, nullptr));
	CHECK_FALSE(psvr2_set_teardown_hook(&head.base, hook, nullptr));
	CHECK(psvr2_set_teardown_hook(&head.base, nullptr, nullptr));
	CHECK(psvr2_set_teardown_hook(&head.base, hook, nullptr));
	os_mutex_destroy(&head.data_lock);
}

TEST_CASE("Sense optical acceptance preserves the legacy device callback")
{
	t_constellation_tracker_device device{};
	t_constellation_tracker_sample sample{};
	device.push_constellation_tracker_sample = [](t_constellation_tracker_device *,
	                                              t_constellation_tracker_sample *s) { s->timestamp_ns = 12; };
	CHECK(t_constellation_tracker_device_push_sample(&device, &sample));
	CHECK(sample.timestamp_ns == 12);
	device.push_optical_sample = [](t_constellation_tracker_device *, t_constellation_tracker_sample *s) {
		s->timestamp_ns = 24;
		return false;
	};
	CHECK_FALSE(t_constellation_tracker_device_push_sample(&device, &sample));
	CHECK(sample.timestamp_ns == 24);
}

TEST_CASE("HID receipt timestamps are optional on existing backends")
{
	h_hid_device hid{};
	hid.read = [](h_hid_device *, uint8_t *, size_t, int) { return 7; };
	int64_t timestamp = 123;
	CHECK(h_hid_read_with_timestamp(&hid, nullptr, 0, 0, &timestamp) == 7);
	CHECK(timestamp == 0);
	hid.read_with_timestamp = [](h_hid_device *, uint8_t *, size_t, int, int64_t *out) {
		if (out)
			*out = 456;
		return 8;
	};
	CHECK(h_hid_read_with_timestamp(&hid, nullptr, 0, 0, &timestamp) == 8);
	CHECK(timestamp == 456);
	CHECK(h_hid_read_with_timestamp(&hid, nullptr, 0, 0, nullptr) == 8);
}

TEST_CASE("Load a supplied PS VR2 calibration without hardware", "[.sense-calibration]")
{
	const char *path = std::getenv("MONADO_SENSE_TEST_CALIBRATION");
	REQUIRE(path != nullptr);
	t_constellation_tracker_params params{};
	xrt_pose pose{};
	bool have = false;
	REQUIRE(psvr2_constellation_load_calibration(path, &params, &pose, &have));
	REQUIRE(params.num_mosaics == 1);
	REQUIRE(params.mosaics[0].num_cameras == 4);
	REQUIRE(have);
}

#ifdef XRT_OS_OSX
#include "pssense/pssense_interface.h"
#include "pssense/pssense_protocol.h"
#include "xrt/xrt_prober.h"
#include <atomic>
#include <cstring>

namespace {
struct FaultHid : h_hid_device
{
	std::atomic<int> writes{0};
	std::atomic<int> reads{0};
	std::atomic<bool> disconnected{false};
	int feature_part = 0;
	FaultHid() : h_hid_device{}
	{
		read = [](h_hid_device *base, uint8_t *out, size_t, int) {
			auto &self = *static_cast<FaultHid *>(base);
			if (self.disconnected)
				return -1;
			const int n = ++self.reads;
			pssense_usb_input_report report{};
			report.report_id = INPUT_REPORT_ID_USB;
			report.common.thumbstick_x = report.common.thumbstick_y = 128;
			report.common.trigger_value = self.writes >= 1 ? 255 : 0;
			report.common.imu_ticks = __cpu_to_le32(n * 3000);
			report.common.device_timestamp_ticks = __cpu_to_le32(n * 3000);
			std::memcpy(out, &report, sizeof(report));
			return (int)sizeof(report);
		};
		write = [](h_hid_device *base, const uint8_t *, size_t size) {
			auto &self = *static_cast<FaultHid *>(base);
			return ++self.writes <= 3 ? -1 : (int)size;
		};
		get_feature = [](h_hid_device *base, uint8_t id, uint8_t *out, size_t) {
			auto &self = *static_cast<FaultHid *>(base);
			pssense_calibration_data calibration{};
			calibration.accel_plus_x = calibration.accel_plus_y = calibration.accel_plus_z = 1000;
			calibration.accel_minus_x = calibration.accel_minus_y = calibration.accel_minus_z = -1000;
			calibration.gyro_plus_x = calibration.gyro_plus_y = calibration.gyro_plus_z = 1000;
			calibration.gyro_minus_x = calibration.gyro_minus_y = calibration.gyro_minus_z = -1000;
			pssense_feature_report report{};
			report.report_id = id;
			const int part = self.feature_part++ % 2;
			report.part_id = part == 0 ? CALIBRATION_DATA_PART_ID_1 : CALIBRATION_DATA_PART_ID_2;
			std::memcpy(report.data, (const uint8_t *)&calibration + part * sizeof(report.data),
			            sizeof(report.data));
			std::memcpy(out, &report, sizeof(report));
			return (int)sizeof(report);
		};
		set_feature = [](h_hid_device *, const uint8_t *, size_t size) { return (int)size; };
		destroy = [](h_hid_device *) {};
	}
};
struct FaultProber : xrt_prober
{
	FaultHid hid;
	FaultProber() : xrt_prober{}
	{
		open_hid_interface = [](xrt_prober *base, xrt_prober_device *, int, h_hid_device **out) {
			*out = &static_cast<FaultProber *>(base)->hid;
			return 0;
		};
		get_string_descriptor = [](xrt_prober *, xrt_prober_device *, xrt_prober_string, unsigned char *out,
		                           size_t) {
			std::memcpy(out, "Mock Sense", 11);
			return 11;
		};
	}
};
} // namespace

TEST_CASE("macOS Sense keeps input alive across output failures and retries")
{
	FaultProber prober;
	xrt_prober_device device{};
	device.product_id = 0x0e45;
	device.bus = XRT_BUS_TYPE_USB;
	xrt_frame_context frames{};
	t_timing_event_sink *sink = nullptr;
	xrt_device *sense = pssense_create(&prober, &device, &frames, &sink);
	REQUIRE(sense != nullptr);
	// Confirm changed input reaches the app while output is still failing.
	bool input_during_failure = false;
	for (int n = 0; n < 100 && !input_during_failure; ++n) {
		sense->update_inputs(sense);
		for (uint32_t i = 0; i < sense->input_count; ++i)
			if (sense->inputs[i].name == XRT_INPUT_PSSENSE_TRIGGER_VALUE)
				input_during_failure = sense->inputs[i].value.vec1.x > 0.9f;
		if (!input_during_failure)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	CHECK(input_during_failure);
	CHECK(prober.hid.writes < 4);
	// The real driver loop sees three failed writes, then a successful retry.
	for (int i = 0; i < 1000 && prober.hid.writes < 4; ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	CHECK(prober.hid.writes >= 4);
	CHECK(prober.hid.reads > 10);
	sense->update_inputs(sense);
	bool pressed = false;
	for (uint32_t i = 0; i < sense->input_count; ++i)
		if (sense->inputs[i].name == XRT_INPUT_PSSENSE_TRIGGER_VALUE)
			pressed = sense->inputs[i].value.vec1.x > 0.9f;
	CHECK(pressed);
	// An actual input disconnection must still terminate polling.
	prober.hid.disconnected = true;
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
	const int writes = prober.hid.writes;
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
	CHECK(prober.hid.writes == writes);
	sense->destroy(sense);
	xrt_frame_context_destroy_nodes(&frames);
}
#endif

#include "psvr2/psvr2_mode4_passthrough.h"
#include "util/u_frame.h"
#include <vector>

namespace {
uint8_t
decode_bc4_pixel(const uint8_t *data, uint32_t x, uint32_t y)
{
	const uint8_t *block = data + ((y / 4) * 256 + x / 4) * 8;
	uint64_t bits = 0;
	for (uint32_t i = 0; i < 6; ++i)
		bits |= (uint64_t)block[2 + i] << (8 * i);
	uint32_t index = (bits >> (3 * ((y % 4) * 4 + x % 4))) & 7;
	if (index < 2)
		return block[index];
	if (block[0] > block[1])
		return ((8 - index) * block[0] + (index - 1) * block[1]) / 7;
	if (index >= 6)
		return index == 6 ? 0 : 255;
	return ((6 - index) * block[0] + (index - 1) * block[1]) / 5;
}
struct Mode4Sink
{
	xrt_frame_sink base{};
	xrt_frame *frame = nullptr;
	Mode4Sink()
	{
		base.push_frame = [](xrt_frame_sink *sink, xrt_frame *f) {
			xrt_frame_reference(&reinterpret_cast<Mode4Sink *>(sink)->frame, f);
		};
	}
	~Mode4Sink()
	{
		xrt_frame_reference(&frame, nullptr);
	}
};
} // namespace

TEST_CASE("Mode 4 passthrough retains image contrast, doubles pixels and excludes USB padding")
{
	std::vector<uint8_t> source(PSVR2_MODE4_PT_SOURCE_SIZE, 0xff);
	for (uint32_t y = 0; y < 508; ++y)
		for (uint32_t x = 0; x < 508; ++x)
			source[y * 512 + x] = (x + y) % 256;
	std::vector<uint8_t> output(PSVR2_MODE4_PT_SIZE + 8, 0xa5);
	REQUIRE(psvr2_mode4_encode_passthrough(source.data(), source.size(), output.data(), PSVR2_MODE4_PT_SIZE));
	int max_error = 0;
	for (uint32_t y = 0; y < 1016; ++y) {
		for (uint32_t x = 0; x < 1024; ++x) {
			int expected = x / 2 < 508 ? source[(y / 2) * 512 + x / 2] : 0;
			int got = decode_bc4_pixel(output.data(), x, y);
			max_error = std::max(max_error, std::abs(got - expected));
			if (x >= 1016)
				REQUIRE(got == 0);
		}
	}
	CHECK(max_error <= 19); // BC4 worst-case 255/14 quantisation, including integer rounding.
	CHECK(output[PSVR2_MODE4_PT_SIZE] == 0xa5);
	CHECK_FALSE(psvr2_mode4_encode_passthrough(source.data(), source.size() - 1, output.data(), output.size()));
	CHECK_FALSE(
	    psvr2_mode4_encode_passthrough(source.data(), source.size(), output.data(), PSVR2_MODE4_PT_SIZE - 1));
}

TEST_CASE("Mode 4 lower camera delivery reaches both passthrough sinks without switching modes")
{
	struct psvr2_hmd hmd
	{
	};
	hmd.camera_mode = PSVR2_CAMERA_MODE_4;
	os_mutex_init(&hmd.data_lock);
	Mode4Sink left, right;
	hmd.passthrough_sinks[0] = &left.base;
	hmd.passthrough_sinks[1] = &right.base;
	std::vector<uint8_t> pair(2 * PSVR2_MODE4_PT_SOURCE_SIZE, 41);
	std::fill(pair.begin() + PSVR2_MODE4_PT_SOURCE_SIZE, pair.end(), 193);
	psvr2_push_mode4_passthrough(&hmd, 5, pair.data(), pair.size(), 1234, 99, 17);
	CHECK(left.frame == nullptr);
	psvr2_push_mode4_passthrough(&hmd, 4, pair.data(), pair.size() - 1, 1234, 99, 17);
	CHECK(left.frame == nullptr);
	psvr2_push_mode4_passthrough(&hmd, 4, pair.data(), pair.size(), 1234, 99, 17);
	REQUIRE(left.frame != nullptr);
	REQUIRE(right.frame != nullptr);
	CHECK(left.frame->format == XRT_FORMAT_BC4);
	CHECK(left.frame->width == 1024);
	CHECK(left.frame->height == 1016);
	CHECK(left.frame->timestamp == 1234);
	CHECK(left.frame->source_timestamp == 99000);
	CHECK(right.frame->source_id == 1);
	CHECK(right.frame->source_sequence == 17);
	CHECK(decode_bc4_pixel(left.frame->data, 10, 10) == 41);
	CHECK(decode_bc4_pixel(right.frame->data, 10, 10) == 193);
	CHECK(hmd.camera_mode == PSVR2_CAMERA_MODE_4);
	CHECK(hmd.mode4_passthrough_pushes_in_flight == 0);
	os_mutex_destroy(&hmd.data_lock);
}

TEST_CASE("Mode 4 passthrough detach drains an in-flight sink callback")
{
	struct psvr2_hmd hmd
	{
	};
	hmd.base.name = XRT_DEVICE_PSVR2;
	hmd.camera_streams_enabled = true;
	hmd.camera_mode = PSVR2_CAMERA_MODE_4;
	os_mutex_init(&hmd.data_lock);
	struct BlockingSink
	{
		xrt_frame_sink base{};
		std::promise<void> entered;
		std::shared_future<void> release;
		BlockingSink()
		{
			base.push_frame = [](xrt_frame_sink *sink, xrt_frame *) {
				auto *self = reinterpret_cast<BlockingSink *>(sink);
				self->entered.set_value();
				self->release.wait();
			};
		}
	} sink;
	std::promise<void> release;
	sink.release = release.get_future().share();
	auto entered = sink.entered.get_future();
	hmd.passthrough_sinks[0] = &sink.base;
	std::vector<uint8_t> pair(2 * PSVR2_MODE4_PT_SOURCE_SIZE, 63);
	auto pushing = std::async(
	    std::launch::async, [&] { psvr2_push_mode4_passthrough(&hmd, 4, pair.data(), pair.size(), 1234, 99, 17); });
	CHECK(entered.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
	auto detach =
	    std::async(std::launch::async, [&] { return psvr2_set_passthrough_sinks(&hmd.base, nullptr, nullptr); });
	CHECK(detach.wait_for(std::chrono::milliseconds(10)) == std::future_status::timeout);
	release.set_value();
	pushing.get();
	CHECK(detach.get() == XRT_SUCCESS);
	CHECK(hmd.passthrough_sinks[0] == nullptr);
	CHECK(hmd.mode4_passthrough_pushes_in_flight == 0);
	os_mutex_destroy(&hmd.data_lock);
}

TEST_CASE("LED detector owns Sense exposure timing outside mode 4")
{
	struct psvr2_hmd hmd
	{
	};
	hmd.camera_mode = PSVR2_CAMERA_MODE_4;
	CHECK_FALSE(psvr2_led_detector_owns_exposure_timing(&hmd));
	hmd.led_detector_blobs = true;
	CHECK_FALSE(psvr2_led_detector_owns_exposure_timing(&hmd));
	hmd.camera_mode = PSVR2_CAMERA_MODE_BOTTOM_SBS_BC4;
	CHECK(psvr2_led_detector_owns_exposure_timing(&hmd));
	hmd.led_detector_blobs = false;
	CHECK_FALSE(psvr2_led_detector_owns_exposure_timing(&hmd));
}

#include "pssense/pssense_position_hold.h"

TEST_CASE("Sense position hold keeps the last valid position instead of the tracking origin")
{
	pssense_position_hold hold{};
	xrt_space_relation rel{};
	rel.relation_flags = XRT_SPACE_RELATION_ORIENTATION_VALID_BIT;
	pssense_position_hold_apply(&hold, &rel);
	CHECK(rel.relation_flags == XRT_SPACE_RELATION_ORIENTATION_VALID_BIT); // nothing to hold yet

	rel.relation_flags = (xrt_space_relation_flags)(XRT_SPACE_RELATION_BITMASK_ALL);
	rel.pose.position = {0.2f, -0.3f, -0.4f};
	pssense_position_hold_apply(&hold, &rel);
	CHECK(rel.relation_flags == XRT_SPACE_RELATION_BITMASK_ALL);

	rel = {};
	rel.relation_flags = (xrt_space_relation_flags)(XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
	                                                XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
	                                                XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT);
	rel.linear_velocity = {1, 1, 1};
	pssense_position_hold_apply(&hold, &rel);
	CHECK((rel.relation_flags & XRT_SPACE_RELATION_POSITION_VALID_BIT) != 0);
	CHECK((rel.relation_flags & XRT_SPACE_RELATION_POSITION_TRACKED_BIT) == 0);
	CHECK((rel.relation_flags & XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT) == 0);
	CHECK((rel.relation_flags & XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT) != 0);
	CHECK(rel.pose.position.x == 0.2f);
	CHECK(rel.pose.position.z == -0.4f);
	CHECK(rel.linear_velocity.x == 0.0f);

	rel = {};
	pssense_position_hold_apply(&hold, &rel);
	CHECK(rel.relation_flags == 0); // no orientation: report nothing

	pssense_position_hold_reset(&hold);
	rel.relation_flags = XRT_SPACE_RELATION_ORIENTATION_VALID_BIT;
	pssense_position_hold_apply(&hold, &rel);
	CHECK((rel.relation_flags & XRT_SPACE_RELATION_POSITION_VALID_BIT) == 0);
}

TEST_CASE("Sense coast integrates the filter velocity only while the IMU shows motion, within limits")
{
	const xrt_vec3 still_gyro = {0.01f, 0, 0}, still_accel = {0, 9.80665f, 0};
	const xrt_vec3 moving_gyro = {1.0f, 0, 0};
	const int64_t ms = 1000000;
	pssense_position_hold hold{};
	xrt_space_relation rel{};

	// Tracked: follow the filter position.
	rel.relation_flags = XRT_SPACE_RELATION_BITMASK_ALL;
	rel.pose.position = {0.1f, -0.3f, -0.4f};
	pssense_position_coast_step(&hold, 0, &rel, still_gyro, still_accel);
	CHECK_FALSE(hold.coasting);
	CHECK(hold.position.x == 0.1f);

	// Validity expires: the coast starts at the last valid position.
	rel.relation_flags = (xrt_space_relation_flags)(XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
	                                                XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT);
	rel.pose.position = {9, 9, 9}; // ignored once invalid
	rel.linear_velocity = {1.0f, 0, 0};
	pssense_position_coast_step(&hold, 15 * ms, &rel, moving_gyro, still_accel);
	REQUIRE(hold.coasting);
	CHECK(hold.position.x == 0.1f);

	// Moving: integrate 1 m/s for 15 ms; still: stay put.
	pssense_position_coast_step(&hold, 30 * ms, &rel, moving_gyro, still_accel);
	CHECK(hold.position.x == Catch::Approx(0.115f).margin(1e-6));
	pssense_position_coast_step(&hold, 45 * ms, &rel, still_gyro, still_accel);
	CHECK(hold.position.x == Catch::Approx(0.115f).margin(1e-6));
	// Linear acceleration alone also counts as motion.
	pssense_position_coast_step(&hold, 60 * ms, &rel, still_gyro, xrt_vec3{0, 11.0f, 0});
	CHECK(hold.position.x == Catch::Approx(0.130f).margin(1e-6));

	// Implausible speed and long sample gaps are ignored.
	rel.linear_velocity = {10.0f, 0, 0};
	pssense_position_coast_step(&hold, 75 * ms, &rel, moving_gyro, still_accel);
	CHECK(hold.position.x == Catch::Approx(0.130f).margin(1e-6));
	rel.linear_velocity = {1.0f, 0, 0};
	pssense_position_coast_step(&hold, 275 * ms, &rel, moving_gyro, still_accel);
	CHECK(hold.position.x == Catch::Approx(0.130f).margin(1e-6));

	// Displacement from the coast start is capped.
	rel.linear_velocity = {3.9f, 0, 0};
	for (int64_t t = 290; t < 1500; t += 15) {
		pssense_position_coast_step(&hold, t * ms, &rel, moving_gyro, still_accel);
	}
	CHECK(hold.position.x == Catch::Approx(0.1f + PSSENSE_COAST_MAX_DISPLACEMENT_M).margin(1e-4));

	// The application relation reports the coasted position, untracked.
	xrt_space_relation app{};
	app.relation_flags = XRT_SPACE_RELATION_ORIENTATION_VALID_BIT;
	pssense_position_hold_apply(&hold, &app);
	CHECK((app.relation_flags & XRT_SPACE_RELATION_POSITION_VALID_BIT) != 0);
	CHECK((app.relation_flags & XRT_SPACE_RELATION_POSITION_TRACKED_BIT) == 0);
	CHECK(app.pose.position.x == Catch::Approx(0.9f).margin(1e-4));

	// After the time limit, motion no longer moves it; a valid pose ends the coast.
	rel.linear_velocity = {-1.0f, 0, 0};
	pssense_position_coast_step(&hold, 3100 * ms, &rel, moving_gyro, still_accel);
	pssense_position_coast_step(&hold, 3115 * ms, &rel, moving_gyro, still_accel);
	CHECK(hold.position.x == Catch::Approx(0.9f).margin(1e-4));
	rel.relation_flags = XRT_SPACE_RELATION_BITMASK_ALL;
	rel.pose.position = {0.2f, 0, 0};
	pssense_position_coast_step(&hold, 3130 * ms, &rel, still_gyro, still_accel);
	CHECK_FALSE(hold.coasting);
	CHECK(hold.position.x == 0.2f);
}

TEST_CASE("6DoF defaults enable the position hold, coast and prior re-acquisition, keeping explicit overrides")
{
	// The only test in this binary that asks for the 6DoF switch, which is read once.
	setenv("PSVR2_SENSE_6DOF", "1", 1);
	unsetenv("PSSENSE_HOLD_POSITION");
	unsetenv("PSSENSE_COAST_POSITION");
	unsetenv("PSVR2_LED_DETECTOR_BLOBS");
	unsetenv("PSVR2_CAMERA_STREAMS");
	unsetenv("PSVR2_CAMERA_MODE");
	setenv("CONSTELLATION_TRACKER_PRIOR_REACQUIRE", "0", 1);

	REQUIRE(psvr2_sense_tracking_requested());
	auto value = [](const char *name) { return std::string(getenv(name) ? getenv(name) : ""); };
	CHECK(value("PSSENSE_HOLD_POSITION") == "1");
	CHECK(value("PSSENSE_COAST_POSITION") == "1");
	CHECK(value("PSVR2_LED_DETECTOR_BLOBS") == "1");
	CHECK(value("PSVR2_CAMERA_STREAMS") == "");
	CHECK(value("PSVR2_CAMERA_MODE") == "");
	CHECK(value("CONSTELLATION_TRACKER_PRIOR_REACQUIRE") == "0"); // an explicit setting wins

	for (const char *name : {"PSVR2_SENSE_6DOF", "PSSENSE_HOLD_POSITION", "PSSENSE_COAST_POSITION",
	                         "PSVR2_LED_DETECTOR_BLOBS", "PSVR2_CAMERA_STREAMS", "PSVR2_CAMERA_MODE",
	                         "CONSTELLATION_TRACKER_PRIOR_REACQUIRE"}) {
		unsetenv(name);
	}
}
