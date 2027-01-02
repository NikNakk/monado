// Copyright 2020-2021, Collabora, Ltd.
// Copyright 2026, Beyley Cardellio
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  EuRoC playback functionality
 * @author Mateo de Mayo <mateo.demayo@collabora.com>
 * @author Beyley Cardellio <ep1cm1n10n123@gmail.com>
 * @ingroup drv_euroc
 */

#include "xrt/xrt_frame.h"
#include "xrt/xrt_tracking.h"
#include "xrt/xrt_frameserver.h"

#include "os/os_threading.h"

#include "util/u_debug.h"
#include "util/u_misc.h"
#include "util/u_time.h"
#include "util/u_var.h"
#include "util/u_sink.h"
#include "util/u_frameserver.h"
#include "util/u_json.hpp"
#include "util/u_catch_guard.hpp"

#include "tracking/t_frame_cv_mat_wrapper.hpp"
#include "tracking/t_tracking.h"
#include "tracking/t_euroc_recorder.h"

#include "math/m_api.h"
#include "math/m_filter_fifo.h"

#include "euroc_driver.h"
#include "euroc_interface.h"

#include <algorithm>
#include <cstring>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <fstream>
#include <optional>


//! @see euroc_player_playback_config
DEBUG_GET_ONCE_LOG_OPTION(euroc_log, "EUROC_LOG", U_LOGGING_WARN)
DEBUG_GET_ONCE_OPTION(gt_device_name, "EUROC_GT_DEVICE_NAME", nullptr)
DEBUG_GET_ONCE_OPTION(cam_count, "EUROC_CAM_COUNT", nullptr)
DEBUG_GET_ONCE_OPTION(imu_count, "EUROC_IMU_COUNT", nullptr)
DEBUG_GET_ONCE_OPTION(color, "EUROC_COLOR", nullptr)
DEBUG_GET_ONCE_OPTION(gt, "EUROC_GT", nullptr)
DEBUG_GET_ONCE_OPTION(skip_first, "EUROC_SKIP_FIRST", "0%")
DEBUG_GET_ONCE_FLOAT_OPTION(play_for, "EUROC_PLAY_FOR", 0.0f)
DEBUG_GET_ONCE_FLOAT_OPTION(scale, "EUROC_SCALE", 1.0f)
DEBUG_GET_ONCE_BOOL_OPTION(max_speed, "EUROC_MAX_SPEED", false)
DEBUG_GET_ONCE_FLOAT_OPTION(speed, "EUROC_SPEED", 1.0f)
DEBUG_GET_ONCE_BOOL_OPTION(paused, "EUROC_PAUSED", false)
DEBUG_GET_ONCE_BOOL_OPTION(send_all_imus_first, "EUROC_SEND_ALL_IMUS_FIRST", false)
DEBUG_GET_ONCE_BOOL_OPTION(play_from_start, "EUROC_PLAY_FROM_START", false)
DEBUG_GET_ONCE_BOOL_OPTION(print_progress, "EUROC_PRINT_PROGRESS", false)
DEBUG_GET_ONCE_FLOAT_OPTION(cam_delay_ms, "EUROC_CAM_DELAY_MS", 0.0f)
DEBUG_GET_ONCE_FLOAT_OPTION(imu_delay_ms, "EUROC_IMU_DELAY_MS", 0.0f)

#define EUROC_PLAYER_STR "Euroc Player"

using std::find_if;
using std::ifstream;
using std::optional;
using std::stof;
using std::string;
using std::to_string;
using std::vector;
using xrt::auxiliary::util::json::JSONNode;

struct img_sample
{
	timepoint_ns timestamp_ns;
	uint64_t sequence_id;
	string path;
};

template <typename T> struct stream_state
{
	ssize_t latest_sent{-1};
	//! Samples are delivered this long after their timestamp; the timestamp itself is left untouched.
	time_duration_ns delay_ns{0};
	vector<T> samples{}; //!< List of all image names to read from the dataset per cameras

	optional<T *>
	peekNext(timepoint_ns playback_ns)
	{
		if (this->samples.size() == 0) {
			return std::nullopt;
		}

		if (this->latest_sent == (static_cast<ssize_t>(this->samples.size()) - 1)) {
			return std::nullopt;
		}

		auto &next = this->samples[this->latest_sent + 1];
		if (playback_ns >= next.timestamp_ns + this->delay_ns) {
			return &next;
		}
		return std::nullopt;
	}

	optional<T *>
	getNext(timepoint_ns playback_ns)
	{
		auto next = this->peekNext(playback_ns);
		if (next.has_value()) {
			this->latest_sent++;
		}
		return next;
	}

	optional<timepoint_ns>
	nextTimestamp()
	{
		if (this->samples.size() == 0) {
			return std::nullopt;
		}

		if (this->latest_sent == (static_cast<ssize_t>(this->samples.size()) - 1)) {
			return std::nullopt;
		}

		return this->samples[this->latest_sent + 1].timestamp_ns + this->delay_ns;
	}

	void
	skipUntil(timepoint_ns ts)
	{
		while (latest_sent + 1 < static_cast<ssize_t>(samples.size()) &&
		       samples[latest_sent + 1].timestamp_ns < ts) {
			latest_sent++;
		}
	}
};

using camera_stream = stream_state<img_sample>;
using imu_stream = stream_state<xrt_imu_sample>;
using gt_stream = stream_state<xrt_pose_sample>;

enum euroc_player_ui_state : std::uint8_t
{
	UNINITIALIZED = 0,
	NOT_STREAMING,
	STREAM_PLAYING,
	STREAM_PAUSED,
	STREAM_ENDED,
};

/*!
 * Euroc player is in charge of the playback of a particular dataset.
 *
 * @implements xrt_fs
 * @implements xrt_frame_node
 */
struct euroc_player
{
	xrt_fs base;
	xrt_frame_node node;

	// Sinks
	xrt_frame_sink cam_sinks[XRT_TRACKING_MAX_FRAME_SOURCES]; //!< Intermediate sink for each camera frames
	xrt_imu_sink imu_sinks[XRT_TRACKING_MAX_IMUS];            //!< Intermediate sink for IMU samples
	xrt_slam_sinks in_sinks;                                  //!< Pointers to intermediate sinks
	xrt_slam_sinks out_sinks;                                 //!< Pointers to downstream sinks

	u_logging_level log_level;             //!< Log messages with this priority and onwards
	euroc_player_dataset_info dataset;     //!< Contains information about the source dataset
	euroc_player_playback_config playback; //!< Playback information. Prefer to fill it before stream start
	xrt_fs_mode mode;                      //!< The only fs mode the euroc dataset provides
	bool is_running;                       //!< Set only at start, stop and end of frameserver stream
	os_thread_helper play_thread;

	timepoint_ns playback_ns;   //!< The playback timestamp of the stream.
	vector<imu_stream> imus;    //!< The list of IMUs in this dataset.
	vector<camera_stream> cams; //!< The list of cameras in this dataset.
	gt_stream gt;               //!< The state of the ground truth player.

	timepoint_ns base_ns; //!< Earliest sample timestamp

	// UI related fields
	euroc_player_ui_state ui_state;
	u_var_button start_btn;
	u_var_button pause_btn;
	char progress_text[128];
	u_sink_debug ui_cam_sinks[XRT_TRACKING_MAX_FRAME_SOURCES]; //!< Sinks to display cam frames in UI
	m_ff_vec3_f32 *gyro_ffs[XRT_TRACKING_MAX_IMUS];            //!< Used for displaying IMU data
	m_ff_vec3_f32 *accel_ffs[XRT_TRACKING_MAX_IMUS];           //!< Same as `gyro_ff`

	static euroc_player *
	fromXfs(xrt_fs *xfs)
	{
		return reinterpret_cast<euroc_player *>(xfs);
	}
};

static void
euroc_player_start_btn_cb(void *ptr);
static void
euroc_player_set_ui_state(euroc_player *ep, euroc_player_ui_state state);


// Euroc functionality

//! Parse and load all IMU samples into `samples`, assumes data.csv is well formed
//! If `read_n` > 0, read at most that amount of samples
//! Returns whether the appropriate data.csv file could be opened
static bool
euroc_player_preload_imu_data(const string &dataset_path, imu_stream &imu, uint32_t imu_id, int64_t read_n = -1)
{
	string imu_name = "imu" + to_string(imu_id);
	string csv_filename = dataset_path + "/mav0/" + imu_name + "/data.csv";
	ifstream fin{csv_filename};
	if (!fin.is_open()) {
		return false;
	}

	auto &samples = imu.samples;

	constexpr int COLUMN_COUNT = 6; // EuRoC imu columns: ts wx wy wz ax ay az
	string line;
	getline(fin, line); // Skip header line

	while (getline(fin, line) && read_n-- != 0) {
		timepoint_ns timestamp;
		double v[COLUMN_COUNT];
		size_t i = 0;
		size_t j = line.find(',');
		timestamp = stoll(line.substr(i, j));
		for (size_t k = 0; k < COLUMN_COUNT; k++) {
			i = j;
			j = line.find(',', i + 1);
			v[k] = stod(line.substr(i + 1, j));
		}

		xrt_imu_sample sample{timestamp, {v[3], v[4], v[5]}, {v[0], v[1], v[2]}};
		samples.push_back(sample);
	}
	return true;
}

static string
slurp(ifstream &in)
{
	std::ostringstream sstr;
	sstr << in.rdbuf();
	return sstr.str();
}

static xrt_imu_sensor_calibration
euroc_player_parse_imu_sensor_calibration(const JSONNode &node, const string &name)
{
	return xrt_imu_sensor_calibration{
	    .noise_density = node[name + "_noise_density"].asDouble(),
	    .scale_factor_noise_density = node[name + "_scale_factor_noise_density"].asDouble(),
	    .cross_axis_noise_density = node[name + "_cross_axis_noise_density"].asDouble(),
	    .axis_saturation = node[name + "_axis_saturation"].asDouble(),
	    .saturated_noise_density = node[name + "_saturated_noise_density"].asDouble(),
	    .bias_random_walk = node[name + "_random_walk"].asDouble(),
	    .bias_initial_sigma = node[name + "_bias_initial_sigma"].asDouble(),
	};
}

//! Loads the IMU calibration from the IMU's sensor.json, if the dataset has one.
static void
euroc_player_load_imu_calibration(const string &dataset_path, euroc_player_dataset_imu &imu, uint32_t imu_id)
{
	imu.has_imu_calibration = false;

	ifstream fin_json{dataset_path + "/mav0/imu" + to_string(imu_id) + "/sensor.json"};
	if (!fin_json.is_open()) {
		return;
	}
	string json_contents = slurp(fin_json);

	try {
		JSONNode sensor{json_contents};
		// Datasets from before the noise model only have the standard EuRoC noise keys.
		if (!cJSON_HasObjectItem(sensor.getCJSON(), "gyroscope_scale_factor_noise_density")) {
			return;
		}

		double rate_hz = sensor["rate_hz"].asDouble();
		if (rate_hz <= 0) {
			rate_hz = 200; // valid default fallback
		}

		imu.imu_calibration = xrt_imu_noise_calibration{
		    .nominal_sample_interval_ns = static_cast<int64_t>(U_TIME_1S_IN_NS / rate_hz),
		    .gyro = euroc_player_parse_imu_sensor_calibration(sensor, "gyroscope"),
		    .accel = euroc_player_parse_imu_sensor_calibration(sensor, "accelerometer"),
		    .accel_scale_random_walk = sensor["accelerometer_scale_random_walk"].asDouble(),
		    .accel_scale_initial_sigma = sensor["accelerometer_scale_initial_sigma"].asDouble(),
		};
		imu.has_imu_calibration = true;
	} catch (std::exception &e) {
		U_LOG_E("Got exception parsing IMU sensor info: %s", e.what());
	}
}

static void
euroc_player_load_imu_led_model(const string &dataset_path, euroc_player_dataset_imu &imu, uint32_t imu_id)
{
	string imu_name = "led_model" + to_string(imu_id);
	string imu_path = dataset_path + "/mav0/" + imu_name;
	string csv_filename = imu_path + "/data.csv";
	string json_filename = imu_path + "/sensor.json";

	imu.has_led_model = false;

	ifstream fin{csv_filename};
	if (!fin.is_open()) {
		return;
	}

	ifstream fin_json{json_filename};
	if (!fin_json.is_open()) {
		return;
	}
	string json_contents = slurp(fin_json);

	try {
		JSONNode sensor{json_contents};
		if (sensor["sensor_type"].asString() != EUROC_SENSOR_TYPE_LED_MODEL) {
			U_LOG_E("Invalid sensor type %s, expected led_model_mnd",
			        sensor["sensor_type"].asString().c_str());
			return;
		}

		imu.led_model.match_parameters.min_leds_for_correspondence_search_without_prior =
		    sensor["min_leds_for_correspondence_search_without_prior"].asInt();
		imu.led_model.match_parameters.min_leds_for_correspondence_search_with_prior =
		    sensor["min_leds_for_correspondence_search_with_prior"].asInt();
	} catch (std::exception &e) {
		U_LOG_E("Got exception parsing led model sensor info: %s", e.what());
		return;
	}

	/*
	 * #pos_x [m],pos_y [m],pos_z [m],norm_x [unit],norm_y [unit],norm_z [unit],radius [m],visibility_angle [rad],id
	 * then optionally lensing_n,lensing_c0..lensing_c3, older datasets don't have these, so they're optional.
	 */
	constexpr size_t BASE_COLUMN_COUNT = 9;
	constexpr size_t LENSING_COLUMN = BASE_COLUMN_COUNT;
	constexpr size_t MAX_COLUMN_COUNT = BASE_COLUMN_COUNT + 1 + T_CONSTELLATION_LED_LENSING_MAX_COEFFICIENTS;
	string line;
	getline(fin, line); // Skip header line

	while (getline(fin, line)) {
		double v[MAX_COLUMN_COUNT] = {};
		size_t num_columns = 0;
		size_t i = 0;
		while (num_columns < MAX_COLUMN_COUNT && i <= line.size()) {
			size_t j = line.find(',', i);
			v[num_columns++] = stod(line.substr(i, j == string::npos ? string::npos : j - i));
			if (j == string::npos) {
				break;
			}
			i = j + 1;
		}

		if (num_columns < BASE_COLUMN_COUNT) {
			U_LOG_E("LED model row has %zu columns, expected at least %zu", num_columns, BASE_COLUMN_COUNT);
			continue;
		}

		if (imu.led_model.led_count >= XRT_CONSTELLATION_MAX_LEDS_PER_DEVICE) {
			U_LOG_E("EuRoC LED model has more than the max %d leds!",
			        XRT_CONSTELLATION_MAX_LEDS_PER_DEVICE);
			break;
		}

		t_constellation_tracker_led led{};
		led.position.x = v[0];
		led.position.y = v[1];
		led.position.z = v[2];
		led.normal.x = v[3];
		led.normal.y = v[4];
		led.normal.z = v[5];
		led.radius_m = v[6];
		led.visibility_angle = v[7];
		led.id = static_cast<t_constellation_led_id_it>(v[8]);
		if (num_columns > LENSING_COLUMN) {
			const size_t num_coefficients =
			    std::min<size_t>(static_cast<size_t>(v[LENSING_COLUMN]), num_columns - LENSING_COLUMN - 1);
			led.lensing.num_coefficients = static_cast<uint32_t>(num_coefficients);
			for (size_t c = 0; c < num_coefficients; c++) {
				led.lensing.coefficients[c] = static_cast<float>(v[LENSING_COLUMN + 1 + c]);
			}
		}
		imu.led_storage[imu.led_model.led_count++] = led;
	}
	imu.has_led_model = true;
}

/*!
 * Parse and load ground truth device name and trajectory into `gtdev` and
 * `trajectory` respectively
 *
 * @param[in] dataset_path
 * @param[in, out] gtdev The name of the groundtruth device found in the dataset if any or `nullptr`.
 * Groundtruth data can come from different devices, so we use the first of:
 * 1. The value prespecified in `gtdev`
 * 2. vicon0: found in euroc "vicon room" datasets
 * 3. mocap0: found in TUM-VI datasets with euroc format
 * 4. state_groundtruth_estimate0: found in euroc as a postprocessed ground truth (we only use first 7 columns)
 * 5. leica0: found in euroc "machine hall" datasets, only positional ground truth
 * @param[out] gt The read ground truth object
 * @param[in] read_n If > 0, read at most that amount of gt poses
 *
 * @returns Whether the appropriate data.csv file could be opened
 */
static bool
euroc_player_preload_gt_data(const string &dataset_path, const char *&gtdev, gt_stream &gt, int64_t read_n = -1)
{
	vector<const char *> gt_devices = {"vicon0", "mocap0", "state_groundtruth_estimate0", "leica0"};
	if (gtdev != nullptr && !string(gtdev).empty()) {
		gt_devices.insert(gt_devices.begin(), gtdev);
	}

	ifstream fin;
	for (const char *device : gt_devices) {
		string csv_filename = dataset_path + "/mav0/" + device + "/data.csv";
		fin = ifstream{csv_filename};
		if (fin.is_open()) {
			gtdev = device;
			break;
		}
	}

	if (!fin.is_open()) {
		return false;
	}

	constexpr int COLUMN_COUNT = 7; // EuRoC groundtruth columns: ts px py pz qw qx qy qz
	string line;
	getline(fin, line); // Skip header line

	auto &trajectory = gt.samples;

	while (getline(fin, line) && read_n-- != 0) {
		timepoint_ns timestamp;
		float v[COLUMN_COUNT] = {0, 0, 0, 1, 0, 0, 0}; // Set identity orientation for leica0
		size_t i = 0;
		size_t j = line.find(',');
		timestamp = stoll(line.substr(i, j));
		for (size_t k = 0; k < COLUMN_COUNT && j != string::npos; k++) {
			i = j;
			j = line.find(',', i + 1);
			v[k] = stof(line.substr(i + 1, j));
		}

		xrt_pose pose = {{v[4], v[5], v[6], v[3]}, {v[0], v[1], v[2]}};
		trajectory.push_back({timestamp, pose});
	}
	return true;
}

//! Parse and load image names and timestamps into `samples`
//! If read_n > 0, read at most that amount of samples
//! Returns whether the appropriate data.csv file could be opened
static bool
euroc_player_preload_img_data(const string &dataset_path, camera_stream &cam, uint32_t cam_id, int64_t read_n = -1)
{
	// Parse image data, assumes data.csv is well formed
	string cam_name = "cam" + to_string(cam_id);
	string imgs_path = dataset_path + "/mav0/" + cam_name + "/data";
	string csv_filename = dataset_path + "/mav0/" + cam_name + "/data.csv";
	ifstream fin{csv_filename};
	if (!fin.is_open()) {
		return false;
	}

	auto &samples = cam.samples;

	int64_t remaining = read_n;

	string line;
	getline(fin, line); // Skip header line
	while (getline(fin, line) && remaining-- != 0) {
		size_t i = line.find(',');
		timepoint_ns timestamp = stoll(line.substr(0, i));
		string img_name_tail = line.substr(i + 1);

		// Standard euroc datasets use CRLF line endings, so let's remove the extra '\r'
		if (img_name_tail.back() == '\r') {
			img_name_tail.pop_back();
		}

		string img_name = std::string(imgs_path).append("/").append(img_name_tail);
		img_sample sample{timestamp, samples.size(), img_name};
		samples.push_back(sample);
	}

	string seqids_csv_filename = dataset_path + "/mav0/" + cam_name + "/data_seqids.csv";
	ifstream seqids_fin{seqids_csv_filename};
	if (!seqids_fin.is_open()) {
		// No sequence IDs
		return true;
	}

	remaining = read_n;

	uint32_t idx = 0;
	getline(seqids_fin, line); // Skip header line
	while (getline(seqids_fin, line) && remaining-- != 0) {
		size_t i = line.find(',');
		timepoint_ns timestamp = stoll(line.substr(0, i));
		string seqid_tail = line.substr(i + 1);

		// Standard euroc datasets use CRLF line endings, so let's remove the extra '\r'
		if (seqid_tail.back() == '\r') {
			seqid_tail.pop_back();
		}

		// Invalid dataset?
		if (idx >= samples.size() || samples[idx].timestamp_ns != timestamp) {
			return false;
		}

		// Set the sequence ID to the dataset's sequence ID
		samples[idx].sequence_id = stoull(seqid_tail);

		idx++;
	}

	return true;
}

static void
euroc_player_load_cam_calib(const string &dataset_path, euroc_player_dataset_camera &cam, uint32_t cam_id)
try {
	cam.calib_valid = false;

	// Parse image data, assumes data.csv is well formed
	string cam_name = "cam" + to_string(cam_id);
	string json_filename = dataset_path + "/mav0/" + cam_name + "/sensor.json";
	ifstream fin{json_filename};
	if (!fin.is_open()) {
		return;
	}

	string contents = slurp(fin);
	JSONNode node{contents};

	try {
		t_camera_calibration calib{};
		xrt_pose pose XRT_POSE_IDENTITY;

		if (node["sensor_type"].asString() != EUROC_SENSOR_TYPE_CAMERA) {
			throw std::runtime_error("Invalid sensor type " + node["sensor_type"].asString("INVALID"));
		}

		auto T_BS = node["T_BS"].asObject();
		if (T_BS["cols"].asInt() != 4 || T_BS["rows"].asInt() != 4 || !T_BS["data"].isArray()) {
			throw std::runtime_error("Invalid T_BS");
		}

		xrt_matrix_4x4 mat;
		auto T_BS_data = T_BS["data"].asArray();
		for (uint32_t i = 0; i < 16; i++) {
			mat.v[i] = T_BS_data[i].asDouble();
		}
		math_matrix_4x4_transpose(&mat, &mat); // row major (EuRoC) -> col major (Monado)
		math_pose_from_isometry(&mat, &pose);

		auto resolution = node["resolution"].asArray();
		calib.image_size_pixels.w = resolution[0].asInt(-1);
		calib.image_size_pixels.h = resolution[1].asInt(-1);
		if (calib.image_size_pixels.w == -1 || calib.image_size_pixels.h == -1) {
			throw std::runtime_error("Missing image size (pixels)");
		}

		calib.distortion_model = t_euroc_model_to_distortion_model(node["distortion_model"].asString().c_str());

		auto intrinsics = node["intrinsics"].asArray();
		t_camera_calibration_fill_intrinsics( //
		    &calib,                           //
		    intrinsics[0].asDouble(),         //
		    intrinsics[1].asDouble(),         //
		    intrinsics[2].asDouble(),         //
		    intrinsics[3].asDouble());        //

		auto distortion_coefficients = node["distortion_coefficients"].asArray();
		for (uint32_t i = 0;
		     i < distortion_coefficients.size() && i < ARRAY_SIZE(calib.distortion_parameters_as_array); i++) {
			calib.distortion_parameters_as_array[i] = distortion_coefficients[i].asDouble();
		}

		cam.calib = calib;
		cam.pose = pose;
		cam.calib_valid = true;
	} catch (std::exception &e) {
		U_LOG_E("Failed to load EuRoC camera calibration, got %s", e.what());
	}

	return;
}
U_CATCH_GUARDS_WITH_RETURN() // this is safe since calib_valid is always false if an exception throws

//! Trims cameras sequences so that they all start and end at the same time generally
//! Note that this function does not guarantee that the dataset is free of framedrops
//! and it assumes it is properly formatted with monotonically increasing timestamps.
static void
euroc_player_match_cams_seqs(euroc_player *ep)
{
	// Find newest first timestamp and oldest last timestamp
	timepoint_ns first_ts = INT64_MIN;
	timepoint_ns last_ts = INT64_MAX;
	for (const camera_stream &cam : ep->cams) {
		auto &imgs = cam.samples;
		EUROC_ASSERT(!imgs.empty(), "Camera with no samples");

		timepoint_ns cam_first_ts = imgs.front().timestamp_ns;
		if (cam_first_ts > first_ts) {
			first_ts = cam_first_ts;
		}

		timepoint_ns cam_last_ts = imgs.back().timestamp_ns;
		if (cam_last_ts < last_ts) {
			last_ts = cam_last_ts;
		}
	}

	// Trim dataset so that all cameras start and end at the same time
	for (camera_stream &cam : ep->cams) {
		auto &imgs = cam.samples;
		imgs.erase(         //
		    std::remove_if( //
		        imgs.begin(), imgs.end(),
		        [&](const img_sample &s) {
			        return s.timestamp_ns < first_ts || s.timestamp_ns > last_ts; //
		        }),
		    imgs.end());
	}
}

static void
euroc_player_preload(euroc_player *ep)
{
	for (uint32_t i = 0; i < ep->imus.size(); i++) {
		auto &imu = ep->imus[i];
		imu = imu_stream{};
		imu.delay_ns = ep->playback.imu_delay_ns;
		euroc_player_preload_imu_data(ep->dataset.path, imu, i);
	}

	for (size_t i = 0; i < ep->cams.size(); i++) {
		auto &cam = ep->cams[i];
		cam = camera_stream{};
		cam.delay_ns = ep->playback.cam_delay_ns;
		euroc_player_preload_img_data(ep->dataset.path, cam, i);
	}

	euroc_player_match_cams_seqs(ep);

	if (ep->dataset.has_gt) {
		ep->gt = gt_stream{};
		euroc_player_preload_gt_data(ep->dataset.path, ep->dataset.gt_device_name, ep->gt);
	}

	ep->base_ns = INT64_MAX;
	for (auto &cam : ep->cams) {
		ep->base_ns = MIN(ep->base_ns, cam.samples.front().timestamp_ns);
	}
	for (auto &imu : ep->imus) {
		ep->base_ns = MIN(ep->base_ns, imu.samples.front().timestamp_ns);
	}
	if (!ep->gt.samples.empty()) {
		ep->base_ns = MIN(ep->base_ns, ep->gt.samples.front().timestamp_ns);
	}
}

//! Skips the first seconds of the dataset as specified by the user, returns where playback starts
static timepoint_ns
euroc_player_user_skip(euroc_player *ep)
{
	float skip_first_s = 0;
	if (ep->playback.skip_perc) {
		float skip_percentage = ep->playback.skip_first;
		timepoint_ns last_ts =
		    MAX(ep->cams[0].samples.back().timestamp_ns, ep->imus[0].samples.back().timestamp_ns);
		double dataset_length_s = time_ns_to_s(last_ts - ep->base_ns);
		skip_first_s = dataset_length_s * skip_percentage / 100.0f;
	} else {
		skip_first_s = ep->playback.skip_first;
	}

	time_duration_ns skip_first_ns = skip_first_s * U_TIME_1S_IN_NS;
	timepoint_ns skipped_ts = ep->base_ns + skip_first_ns;
	ep->playback_ns = skipped_ts;

	for (auto &imu : ep->imus) {
		imu.skipUntil(skipped_ts);
	}
	for (auto &cam : ep->cams) {
		cam.skipUntil(skipped_ts);
	}
	ep->gt.skipUntil(skipped_ts);

	return skipped_ts;
}

/*!
 * Determine and fill attributes of the dataset pointed by `path`
 * Assertion fails if `path` does not point to an euroc dataset
 */
static void
euroc_player_fill_dataset_info(const char *path, euroc_player_dataset_info *dataset)
{
	(void)snprintf(dataset->path, sizeof(dataset->path), "%s", path);
	camera_stream cam{};
	imu_stream imu{};
	gt_stream gt{};

	uint32_t i = 0;
	bool has_camera = euroc_player_preload_img_data(dataset->path, cam, i, 1);
	if (has_camera) {
		euroc_player_load_cam_calib(dataset->path, dataset->cams[i], i);
	}
	while (has_camera) {
		has_camera = euroc_player_preload_img_data(dataset->path, cam, ++i, 0);
		if (has_camera) {
			EUROC_ASSERT(i < XRT_TRACKING_MAX_FRAME_SOURCES,
			             "Increase XRT_TRACKING_MAX_FRAME_SOURCES (dataset with at least %u cams)", i);

			euroc_player_load_cam_calib(dataset->path, dataset->cams[i], i);
		}
	}
	uint32_t cam_count = i;

	i = 0;
	bool has_imu = euroc_player_preload_imu_data(dataset->path, imu, i, 0);
	if (has_imu) {
		euroc_player_load_imu_led_model(dataset->path, dataset->imus[i], i);
		euroc_player_load_imu_calibration(dataset->path, dataset->imus[i], i);
	}
	while (has_imu) {
		has_imu = euroc_player_preload_imu_data(dataset->path, imu, ++i, 0);
		if (has_imu) {
			EUROC_ASSERT(i < XRT_TRACKING_MAX_IMUS,
			             "Increase XRT_TRACKING_MAX_IMUS (dataset with at least %u imus)", i);

			euroc_player_load_imu_led_model(dataset->path, dataset->imus[i], i);
			euroc_player_load_imu_calibration(dataset->path, dataset->imus[i], i);
		}
	}
	uint32_t imu_count = i;

	bool has_gt = euroc_player_preload_gt_data(dataset->path, dataset->gt_device_name, gt, 0);
	bool is_valid_dataset = cam_count > 0 && imu_count > 0;
	EUROC_ASSERT(is_valid_dataset, "Invalid dataset %s", path);

	cv::Mat first_cam0_img = cv::imread(cam.samples[0].path, cv::IMREAD_ANYCOLOR);
	dataset->cam_count = cam_count;
	dataset->imu_count = imu_count;
	dataset->is_colored = first_cam0_img.channels() == 3;
	dataset->has_gt = has_gt;
	dataset->width = first_cam0_img.cols;
	dataset->height = first_cam0_img.rows;
}


// Playback functionality

//! Maps a dataset timestamp to the one to send
static timepoint_ns
condition_sample_ts(euroc_player *ep, timepoint_ns ns)
{
	//! @todo: Re-implement USE_SOURCE_TS=0

	return ns;
}

static void
euroc_player_load_next_frame(euroc_player *ep, uint32_t cam_index, xrt_frame *&xf)
{
	auto &cam = ep->cams[cam_index];

	using xrt::auxiliary::tracking::FrameMat;
	img_sample sample = cam.samples[cam.latest_sent];
	ep->playback.scale = CLAMP(ep->playback.scale, 1.0 / 16, 4);

	// Load will be influenced by these playback options
	bool allow_color = ep->playback.color;
	float scale = ep->playback.scale;

	// Load image from disk
	timepoint_ns timestamp = condition_sample_ts(ep, sample.timestamp_ns);
	string img_name = sample.path;
	EUROC_TRACE(ep, "cam%d img t = %" PRId64 " filename = %s", cam_index, timestamp, img_name.c_str());
	cv::ImreadModes read_mode = allow_color ? cv::IMREAD_ANYCOLOR : cv::IMREAD_GRAYSCALE;
	cv::Mat img = cv::imread(img_name, read_mode); // If colored, reads in BGR order

	if (scale != 1.0) {
		cv::Mat tmp;
		cv::resize(img, tmp, cv::Size(), scale, scale);
		img = tmp;
	}

	// Create xrt_frame, it will be freed by FrameMat destructor
	EUROC_ASSERT(xf == nullptr || xf->reference.count > 0, "Must be given a valid or nullptr frame ptr");
	EUROC_ASSERT(timestamp >= 0, "Unexpected negative timestamp");
	//! @todo Not using xrt_stereo_format because we use two sinks. It would
	//! probably be better to refactor everything to use stereo frames instead.
	FrameMat::Params params{XRT_STEREO_FORMAT_NONE, static_cast<uint64_t>(timestamp)};
	auto wrap = img.channels() == 3 ? FrameMat::wrapR8G8B8 : FrameMat::wrapL8;
	wrap(img, &xf, params);

	// Fields that aren't set by FrameMat
	xf->owner = ep;
	xf->source_timestamp = sample.timestamp_ns;
	xf->source_sequence = sample.sequence_id;
	xf->source_id = ep->base.source_id;
}

static void
euroc_player_push_pending_cams(euroc_player *ep)
{
	for (uint32_t i = 0; i < ep->cams.size(); i++) {
		auto &cam = ep->cams[i];

		// Don't check cameras out of playback count
		if (i >= ep->playback.cam_count) {
			break;
		}

		while (auto next = cam.getNext(ep->playback_ns)) {
			xrt_frame *frame = nullptr;
			euroc_player_load_next_frame(ep, i, frame);

			// Push the frame
			xrt_sink_push_frame(ep->in_sinks.cams[i], frame);

			// Drop our reference to the frame
			xrt_frame_reference(&frame, nullptr);

			if (i == 0) {
				size_t fcount = cam.samples.size();
				size_t img_seq = cam.latest_sent + 1;
				(void)snprintf(ep->progress_text, sizeof(ep->progress_text),
				               "Playback %.2f%% - Frame %zu/%zu - IMU %zd/%zu",
				               float(img_seq) / float(fcount) * 100, img_seq, fcount,
				               ep->imus[0].latest_sent + 1, ep->imus[0].samples.size());

				if (ep->playback.print_progress) {
					printf("%s\r", ep->progress_text);
					(void)fflush(stdout);
				}
			}
		}
	}
}

static void
euroc_player_push_pending_imus(euroc_player *ep)
{
	// Iterate all IMU samples
	for (uint32_t i = 0; i < ep->imus.size(); i++) {
		auto &imu = ep->imus[i];

		// Don't check IMUs out of playback count
		if (i >= ep->playback.imu_count) {
			break;
		}

		// Send all pending IMU data
		while (auto next = imu.getNext(ep->playback_ns)) {
			auto sample = *next.value();
			sample.timestamp_ns = condition_sample_ts(ep, sample.timestamp_ns);
			xrt_sink_push_imu(ep->in_sinks.imus[i], &sample);
		}
	}
}

static void
euroc_player_push_all_gt(euroc_player *ep)
{
	if (!ep->out_sinks.gt) {
		return;
	}

	for (xrt_pose_sample &sample : ep->gt.samples) {
		sample.timestamp_ns = condition_sample_ts(ep, sample.timestamp_ns);
		xrt_sink_push_pose(ep->out_sinks.gt, &sample);
	}
}

//! Gets the next sample timestamp, or INT64_MAX if none
static timepoint_ns
euroc_player_get_next_sample_ts(euroc_player *ep)
{
	timepoint_ns next_sample_euroc_ts = INT64_MAX;

	// Only check requested IMUs in the loop
	for (size_t i = 0; i < ep->imus.size() && i < ep->playback.imu_count; i++) {
		auto next = ep->imus[i].nextTimestamp();

		if (next.has_value()) {
			next_sample_euroc_ts = MIN(next_sample_euroc_ts, next.value());
		}
	}

	// Only check requested cameras in the loop
	for (size_t i = 0; i < ep->cams.size() && i < ep->playback.cam_count; i++) {
		auto next = ep->cams[i].nextTimestamp();

		if (next.has_value()) {
			next_sample_euroc_ts = MIN(next_sample_euroc_ts, next.value());
		}
	}

	return next_sample_euroc_ts;
}

static void
euroc_player_sleep_until_next_sample(euroc_player *ep)
{
	timepoint_ns next_sample_euroc_ts = euroc_player_get_next_sample_ts(ep);
	if (next_sample_euroc_ts == INT64_MAX) {
		return;
	}

	// Prevent div by zero.
	double speed = MAX(ep->playback.speed, 0.01);

	time_duration_ns time_until_next_sample_ns = (next_sample_euroc_ts - ep->playback_ns) / speed;
	if (time_until_next_sample_ns > 0) {
		os_nanosleep(time_until_next_sample_ns);
	}
}

static void *
euroc_player_stream(void *ptr)
{
	xrt_fs *xfs = (xrt_fs *)ptr;
	euroc_player *ep = euroc_player::fromXfs(xfs);
	EUROC_INFO(ep, "Starting euroc playback");

	euroc_player_preload(ep);
	const timepoint_ns start_ns = euroc_player_user_skip(ep);

	// Where to stop if only part of the dataset should be played.
	timepoint_ns end_ns = INT64_MAX;
	if (ep->playback.play_for > 0) {
		end_ns = start_ns + (time_duration_ns)(ep->playback.play_for * U_TIME_1S_IN_NS);
		EUROC_INFO(ep, "Playing %.1fs of the dataset", ep->playback.play_for);
	}

	// Push all IMU samples now if requested
	if (ep->playback.send_all_imus_first) {
		for (uint32_t i = 0; i < ep->imus.size(); i++) {
			auto &imu = ep->imus[i];
			while (auto src_sample = imu.getNext(end_ns)) {
				xrt_imu_sample sample = *src_sample.value();
				sample.timestamp_ns = condition_sample_ts(ep, sample.timestamp_ns);
				xrt_sink_push_imu(ep->in_sinks.imus[i], &sample);
			}
		}
	}

	// Push ground truth trajectory now if available (and not disabled)
	if (ep->playback.gt) {
		euroc_player_push_all_gt(ep);
	}

	timepoint_ns last = os_monotonic_get_ns();
	while (os_thread_helper_is_running(&ep->play_thread)) {
		// if we're paused, sleep to not use CPU
		if (ep->playback.paused) {
			constexpr int64_t PAUSE_POLL_INTERVAL_NS = 15L * U_TIME_1MS_IN_NS;
			os_nanosleep(PAUSE_POLL_INTERVAL_NS);
			last = os_monotonic_get_ns();
			continue;
		}

		const timepoint_ns next_ns = euroc_player_get_next_sample_ts(ep);
		if (next_ns == INT64_MAX || next_ns > end_ns) {
			break;
		}

		if (!ep->playback.max_speed) {
			euroc_player_sleep_until_next_sample(ep);
		}

		timepoint_ns now = os_monotonic_get_ns();
		time_duration_ns mono_elapsed = (now - last);
		time_duration_ns euroc_elapsed = mono_elapsed * ep->playback.speed;
		last = now;

		timepoint_ns target_ns;
		if (!ep->playback.max_speed) {
			target_ns = ep->playback_ns + euroc_elapsed;
		} else {
			target_ns = euroc_player_get_next_sample_ts(ep);
		}
		target_ns = MIN(target_ns, end_ns);

		while (true) {
			// Get the next sample's timestamp
			timepoint_ns next_sample_ns = euroc_player_get_next_sample_ts(ep);
			if (next_sample_ns == INT64_MAX) {
				break;
			}

			// If the next sample is past our target, we're done.
			if (next_sample_ns > target_ns) {
				break;
			}

			// Set the playback timestamp to the next sample
			ep->playback_ns = next_sample_ns;

			// Push any pending data
			euroc_player_push_pending_imus(ep);
			euroc_player_push_pending_cams(ep);
		}

		// Update to the final target now that there's no more samples left in timestamp order
		ep->playback_ns = target_ns;
	}

	ep->is_running = false;

	EUROC_INFO(ep, "Euroc dataset playback finished");
	euroc_player_set_ui_state(ep, STREAM_ENDED);

	return nullptr;
}


// Frame server functionality

static xrt_result_t
euroc_player_enumerate_modes(xrt_fs *xfs, xrt_fs_mode **out_modes, uint32_t *out_count)
{
	euroc_player *ep = euroc_player::fromXfs(xfs);

	// Should be freed by caller
	xrt_fs_mode *modes = U_TYPED_ARRAY_CALLOC(xrt_fs_mode, 1);
	if (modes == nullptr) {
		EUROC_ERROR(ep, "Unable to calloc euroc playback modes");
		return XRT_ERROR_ALLOCATION;
	}

	// At first, it would sound like a good idea to list all possible playback
	// modes here, however it gets more troublesome than it is worth, and there
	// doesn't seem to be a good reason to use this feature here. Having said
	// that, a basic fs mode will be provided, which consists of only the original
	// properties of the dataset, and ignores the other playback options that can
	// be tweaked in the UI.
	modes[0] = ep->mode;

	*out_modes = modes;
	*out_count = 1;

	return XRT_SUCCESS;
}

static xrt_result_t
euroc_player_configure_capture(xrt_fs *xfs, xrt_fs_capture_parameters *cp)
{
	// Noop, this is a playback routine, there's no parameters to support.
	return XRT_SUCCESS;
}

#define DEFINE_RECEIVE_CAM(cam_id)                                                                                     \
	static void receive_cam##cam_id(xrt_frame_sink *sink, xrt_frame *xf)                                           \
	{                                                                                                              \
		euroc_player *ep = container_of(sink, euroc_player, cam_sinks[cam_id]);                                \
		EUROC_TRACE(ep, "cam%d img t=%" PRId64 " source_t=%" PRId64, cam_id, xf->timestamp,                    \
		            xf->source_timestamp);                                                                     \
		u_sink_debug_push_frame(&ep->ui_cam_sinks[cam_id], xf);                                                \
		if (ep->out_sinks.cams[cam_id] && cam_id < ep->playback.cam_count) {                                   \
			xrt_sink_push_frame(ep->out_sinks.cams[cam_id], xf);                                           \
		}                                                                                                      \
	}

XRT_TRACKING_FOR_EACH_FRAME_SOURCE(DEFINE_RECEIVE_CAM)

#undef DEFINE_RECEIVE_CAM

#define DEFINE_RECEIVE_IMU(imu_id)                                                                                     \
	static void receive_imu##imu_id(xrt_imu_sink *sink, xrt_imu_sample *s)                                         \
	{                                                                                                              \
		euroc_player *ep = container_of(sink, euroc_player, imu_sinks[imu_id]);                                \
                                                                                                                       \
		timepoint_ns ts = s->timestamp_ns;                                                                     \
		xrt_vec3_f64 a = s->accel_m_s2;                                                                        \
		xrt_vec3_f64 w = s->gyro_rad_secs;                                                                     \
                                                                                                                       \
		const xrt_vec3 gyro{(float)w.x, (float)w.y, (float)w.z};                                               \
		const xrt_vec3 accel{(float)a.x, (float)a.y, (float)a.z};                                              \
		m_ff_vec3_f32_push(ep->gyro_ffs[imu_id], &gyro, ts);                                                   \
		m_ff_vec3_f32_push(ep->accel_ffs[imu_id], &accel, ts);                                                 \
                                                                                                                       \
		EUROC_TRACE(ep, "imu t=%" PRId64 " ax=%f ay=%f az=%f wx=%f wy=%f wz=%f", ts, a.x, a.y, a.z, w.x, w.y,  \
		            w.z);                                                                                      \
		if (ep->out_sinks.imus[imu_id] && imu_id < ep->playback.imu_count) {                                   \
			xrt_sink_push_imu(ep->out_sinks.imus[imu_id], s);                                              \
		}                                                                                                      \
	}

XRT_TRACKING_FOR_EACH_IMU(DEFINE_RECEIVE_IMU)

#undef DEFINE_RECEIVE_IMU

/*!
 * This is the @ref xrt_fs stream start method, however as the euroc playback
 * is heavily customizable, it will be managed through the UI. So, unless
 * EUROC_PLAY_FROM_START is set, this will not start outputting frames until
 * the user clicks the start button.
 */
static xrt_result_t
euroc_player_stream_start(xrt_fs *xfs, xrt_frame_sink *xs, xrt_fs_capture_type capture_type, uint32_t descriptor_index)
{
	euroc_player *ep = euroc_player::fromXfs(xfs);

	if (xs == nullptr && capture_type == XRT_FS_CAPTURE_TYPE_TRACKING) {
		EUROC_INFO(ep, "Starting Euroc Player in tracking mode");
		if (ep->out_sinks.cams[0] == nullptr) {
			EUROC_WARN(ep, "No cam0 sink provided, will keep running but tracking is unlikely to work");
		}
		if (ep->playback.play_from_start) {
			euroc_player_start_btn_cb(ep);
		}
	} else if (xs != nullptr && capture_type == XRT_FS_CAPTURE_TYPE_CALIBRATION) {
		EUROC_INFO(ep, "Starting Euroc Player in calibration mode, will stream only cam0 frames right away");
		ep->out_sinks.cams[0] = xs;
		euroc_player_start_btn_cb(ep);
	} else {
		EUROC_ERROR(ep, "Unsupported stream configuration xs=%p capture_type=%d", (void *)xs, capture_type);
		return XRT_ERROR_INVALID_ARGUMENT;
	}

	ep->is_running = true;

	return XRT_SUCCESS;
}

static xrt_result_t
euroc_player_slam_stream_start(xrt_fs *xfs, xrt_slam_sinks *sinks)
{
	euroc_player *ep = euroc_player::fromXfs(xfs);
	ep->out_sinks = *sinks;
	return euroc_player_stream_start(xfs, nullptr, XRT_FS_CAPTURE_TYPE_TRACKING, 0);
}

static xrt_result_t
euroc_player_stream_stop(xrt_fs *xfs)
{
	euroc_player *ep = euroc_player::fromXfs(xfs);
	ep->is_running = false;

	os_thread_helper_stop_and_wait(&ep->play_thread);

	return XRT_SUCCESS;
}

static xrt_result_t
euroc_player_is_running(xrt_fs *xfs, bool *out_is_running)
{
	euroc_player *ep = euroc_player::fromXfs(xfs);
	(*out_is_running) = ep->is_running;
	return XRT_SUCCESS;
}


// Frame node functionality

static void
euroc_player_break_apart(xrt_frame_node *node)
{
	euroc_player *ep = container_of(node, euroc_player, node);
	euroc_player_stream_stop(&ep->base);
}

static void
euroc_player_destroy(xrt_frame_node *node)
{
	euroc_player *ep = container_of(node, euroc_player, node);

	u_var_remove_root(ep);
	for (uint32_t i = 0; i < ep->dataset.cam_count; i++) {
		u_sink_debug_destroy(&ep->ui_cam_sinks[i]);
	}
	for (uint32_t i = 0; i < ep->dataset.imu_count; i++) {
		m_ff_vec3_f32_free(&ep->gyro_ffs[i]);
		m_ff_vec3_f32_free(&ep->accel_ffs[i]);
	}

	// Destroy also stops the thread.
	os_thread_helper_destroy(&ep->play_thread);

	delete ep;
}


// UI functionality

static void
euroc_player_set_ui_state(euroc_player *ep, euroc_player_ui_state state)
{
	// -> UNINITIALIZED -> NOT_STREAMING -> STREAM_PLAYING <-> STREAM_PAUSED
	//                                              └> STREAM_ENDED <┘
	euroc_player_ui_state prev_state = ep->ui_state;
	if (state == NOT_STREAMING) {
		EUROC_ASSERT_(prev_state == UNINITIALIZED);
		ep->pause_btn.disabled = true;
		snprintf(ep->progress_text, sizeof(ep->progress_text), "Stream has not started");
	} else if (state == STREAM_PLAYING) {
		EUROC_ASSERT_(prev_state == NOT_STREAMING || prev_state == STREAM_PAUSED);
		ep->start_btn.disabled = true;
		ep->pause_btn.disabled = false;
		snprintf(ep->pause_btn.label, sizeof(ep->pause_btn.label), "Pause");
	} else if (state == STREAM_PAUSED) {
		EUROC_ASSERT_(prev_state == STREAM_PLAYING);
		snprintf(ep->pause_btn.label, sizeof(ep->pause_btn.label), "Resume");
	} else if (state == STREAM_ENDED) {
		EUROC_ASSERT_(prev_state == STREAM_PLAYING || prev_state == STREAM_PAUSED);
		ep->pause_btn.disabled = true;
	} else {
		EUROC_ASSERT(false, "Unexpected UI state transition from %d to %d", prev_state, state);
	}
	ep->ui_state = state;
}

static void
euroc_player_start_btn_cb(void *ptr)
{
	euroc_player *ep = (euroc_player *)ptr;

	int ret = os_thread_helper_start(&ep->play_thread, euroc_player_stream, ep);
	EUROC_ASSERT(ret == 0, "Thread launch failure");

	euroc_player_set_ui_state(ep, STREAM_PLAYING);
}

static void
euroc_player_pause_btn_cb(void *ptr)
{
	//! @note: if you have groundtruth, pausing will unsync it from the tracker.

	euroc_player *ep = (euroc_player *)ptr;
	ep->playback.paused = !ep->playback.paused;

	euroc_player_set_ui_state(ep, ep->playback.paused ? STREAM_PAUSED : STREAM_PLAYING);
}

static void
euroc_player_setup_gui(euroc_player *ep)
{
	// Set sinks to display in UI
	for (uint32_t i = 0; i < ep->dataset.cam_count; i++) {
		u_sink_debug_init(&ep->ui_cam_sinks[i]);
	}
	for (uint32_t i = 0; i < ep->dataset.imu_count; i++) {
		m_ff_vec3_f32_alloc(&ep->gyro_ffs[i], 1000);
		m_ff_vec3_f32_alloc(&ep->accel_ffs[i], 1000);
	}

	// Set button callbacks
	ep->start_btn.cb = euroc_player_start_btn_cb;
	ep->start_btn.ptr = ep;
	ep->pause_btn.cb = euroc_player_pause_btn_cb;
	ep->pause_btn.ptr = ep;
	euroc_player_set_ui_state(ep, NOT_STREAMING);

	// Add UI wigets
	u_var_add_root(ep, "Euroc Player", false);
	u_var_add_ro_text(ep, ep->dataset.path, "Dataset");
	u_var_add_ro_text(ep, ep->progress_text, "Progress");
	u_var_add_button(ep, &ep->start_btn, "Start");
	u_var_add_button(ep, &ep->pause_btn, "Pause");
	u_var_add_log_level(ep, &ep->log_level, "Log level");

	u_var_add_gui_header(ep, nullptr, "Playback Options");
	u_var_add_ro_text(ep, "Set these before starting the stream", "Note");
	u_var_add_u32(ep, &ep->playback.cam_count, "Use N cams (if available)");
	u_var_add_u32(ep, &ep->playback.imu_count, "Use N IMUs (if available)");
	u_var_add_bool(ep, &ep->playback.color, "Color (if available)");
	u_var_add_bool(ep, &ep->playback.gt, "Groundtruth (if available)");
	u_var_add_bool(ep, &ep->playback.skip_perc, "Skip percentage, otherwise skips seconds");
	u_var_add_f32(ep, &ep->playback.skip_first, "How much to skip");
	u_var_add_f32(ep, &ep->playback.play_for, "Seconds to play after skipping, 0 for all");
	u_var_add_f32(ep, &ep->playback.scale, "Scale");
	u_var_add_bool(ep, &ep->playback.max_speed, "Max speed");
	u_var_add_f64(ep, &ep->playback.speed, "Speed");
	u_var_add_bool(ep, &ep->playback.send_all_imus_first, "Send all IMU samples first");

	u_var_add_gui_header(ep, nullptr, "Streams");
	for (uint32_t i = 0; i < ep->dataset.imu_count; i++) {
		char label[] = "IMU(X) NNNNNNNNNN";
		(void)snprintf(label, sizeof(label), "IMU(G) %d", i);
		u_var_add_ro_ff_vec3_f32(ep, ep->gyro_ffs[i], label);
		(void)snprintf(label, sizeof(label), "IMU(A) %d", i);
		u_var_add_ro_ff_vec3_f32(ep, ep->accel_ffs[i], label);
	}
	for (uint32_t i = 0; i < ep->dataset.cam_count; i++) {
		char label[] = "Camera NNNNNNNNNN";
		(void)snprintf(label, sizeof(label), "Camera %d", i);
		u_var_add_sink_debug(ep, &ep->ui_cam_sinks[i], label);
	}
}

extern "C" void
euroc_player_fill_default_config_for(euroc_player_config *config, const char *dataset_path)
{
	euroc_player_dataset_info dataset = {};
	dataset.gt_device_name = debug_get_option_gt_device_name();
	euroc_player_fill_dataset_info(dataset_path, &dataset);

	euroc_player_playback_config playback = {};
	const char *cam_count = debug_get_option_cam_count();
	const char *imu_count = debug_get_option_imu_count();
	const char *color = debug_get_option_color();
	const char *gt = debug_get_option_gt();
	const char *skip_option = debug_get_option_skip_first();
	playback.cam_count = (int)debug_string_to_num(cam_count, dataset.cam_count);
	playback.imu_count = (int)debug_string_to_num(imu_count, dataset.imu_count);
	playback.color = color == nullptr ? dataset.is_colored : debug_string_to_bool(color);
	playback.gt = gt == nullptr ? dataset.has_gt : debug_string_to_bool(gt);
	playback.skip_perc = string(skip_option).back() == '%';
	playback.skip_first = stof(skip_option);
	playback.play_for = debug_get_float_option_play_for();
	playback.scale = debug_get_float_option_scale();
	playback.max_speed = debug_get_bool_option_max_speed();
	playback.speed = debug_get_float_option_speed();
	playback.paused = debug_get_bool_option_paused();
	playback.send_all_imus_first = debug_get_bool_option_send_all_imus_first();
	playback.play_from_start = debug_get_bool_option_play_from_start();
	playback.print_progress = debug_get_bool_option_print_progress();
	playback.cam_delay_ns = (time_duration_ns)(debug_get_float_option_cam_delay_ms() * U_TIME_1MS_IN_NS);
	playback.imu_delay_ns = (time_duration_ns)(debug_get_float_option_imu_delay_ms() * U_TIME_1MS_IN_NS);

	config->log_level = debug_get_log_option_euroc_log();
	config->dataset = dataset;
	config->playback = playback;
}

// Euroc driver creation

extern "C" xrt_fs *
euroc_player_create(xrt_frame_context *xfctx, const char *path, euroc_player_config *config)
{
	// Value-initialize so all the C members are zeroed, can't use braces as that would define a new struct.
	euroc_player *ep = new euroc_player();

	int ret = os_thread_helper_init(&ep->play_thread);
	EUROC_ASSERT(ret == 0, "Thread init failure");

	euroc_player_config *default_config = nullptr;
	if (config == nullptr) {
		default_config = U_TYPED_CALLOC(euroc_player_config);
		euroc_player_fill_default_config_for(default_config, path);
		config = default_config;
	}

	ep->log_level = config->log_level;
	ep->dataset = config->dataset;
	ep->playback = config->playback;

	if (default_config != nullptr) {
		free(default_config);
	}

	ep->mode = xrt_fs_mode{
	    ep->dataset.width,
	    ep->dataset.height,
	    ep->dataset.is_colored ? XRT_FORMAT_R8G8B8 : XRT_FORMAT_R8,
	    // Stereo euroc *is* supported, but we don't expose that through the
	    // xrt_fs interface as it will be managed through two different sinks.
	    XRT_STEREO_FORMAT_NONE,
	};
	EUROC_INFO(ep, "dataset information\n\tpath: %s\n\tcam_count: %d, is_colored: %d, width: %d, height: %d",
	           ep->dataset.path, ep->dataset.cam_count, ep->dataset.is_colored, ep->dataset.width,
	           ep->dataset.height);

	ep->gt = {};
	ep->imus = vector<imu_stream>(ep->dataset.imu_count);
	ep->cams = vector<camera_stream>(ep->dataset.cam_count);

	euroc_player_setup_gui(ep);

	ep->in_sinks.cam_count = ep->dataset.cam_count;

#define DEFINE_RECEIVE_CAM(cam_id)                                                                                     \
	ep->cam_sinks[cam_id].push_frame = receive_cam##cam_id;                                                        \
	ep->in_sinks.cams[cam_id] = &ep->cam_sinks[cam_id];
	XRT_TRACKING_FOR_EACH_FRAME_SOURCE(DEFINE_RECEIVE_CAM)
#undef DEFINE_RECEIVE_CAM

	ep->in_sinks.imu_count = ep->dataset.imu_count;

#define DEFINE_RECEIVE_IMU(imu_id)                                                                                     \
	ep->imu_sinks[imu_id].push_imu = receive_imu##imu_id;                                                          \
	ep->in_sinks.imus[imu_id] = &ep->imu_sinks[imu_id];
	XRT_TRACKING_FOR_EACH_IMU(DEFINE_RECEIVE_IMU)
#undef DEFINE_RECEIVE_IMU

	xrt_fs *xfs = &ep->base;
	u_frameserver_populate_function_pointers(xfs);
	xfs->enumerate_modes = euroc_player_enumerate_modes;
	xfs->configure_capture = euroc_player_configure_capture;
	xfs->stream_start = euroc_player_stream_start;
	xfs->slam_stream_start = euroc_player_slam_stream_start;
	xfs->stream_stop = euroc_player_stream_stop;
	xfs->is_running = euroc_player_is_running;

	(void)snprintf(xfs->name, sizeof(xfs->name), EUROC_PLAYER_STR);
	(void)snprintf(xfs->product, sizeof(xfs->product), EUROC_PLAYER_STR " Product");
	(void)snprintf(xfs->manufacturer, sizeof(xfs->manufacturer), EUROC_PLAYER_STR " Manufacturer");
	(void)snprintf(xfs->serial, sizeof(xfs->serial), EUROC_PLAYER_STR " Serial");
	xfs->source_id = 0xECD0FEED;

	xrt_frame_node *xfn = &ep->node;
	xfn->break_apart = euroc_player_break_apart;
	xfn->destroy = euroc_player_destroy;

	xrt_frame_context_add(xfctx, &ep->node);

	EUROC_DEBUG(ep, "Euroc player created");

	return xfs;
}

void
euroc_player_get_dataset_info(struct xrt_fs *xfs, const struct euroc_player_dataset_info **out_dataset_info)
{
	euroc_player *ep = euroc_player::fromXfs(xfs);

	(*out_dataset_info) = &ep->dataset;
}

extern "C" bool
euroc_player_dataset_imu_get_led_model(const euroc_player_dataset_imu *imu,
                                       t_constellation_tracker_led_model *out_led_model)
{
	if (!imu->has_led_model) {
		return false;
	}

	*out_led_model = imu->led_model;
	out_led_model->leds = const_cast<t_constellation_tracker_led *>(imu->led_storage);

	return true;
}
