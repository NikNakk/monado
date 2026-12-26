// Copyright 2020-2021, Collabora, Ltd.
// Copyright 2023, Jan Schmidt
// Copyright 2024, Joel Valenciano
// Copyright 2025, Beyley Cardellio
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  PSVR2 HMD device
 *
 * @author Jan Schmidt <jan@centricular.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Rylie Pavlik <rylie.pavlik@collabora.com>
 * @author Joel Valenciano <joelv1907@gmail.com>
 * @author Beyley Cardellio <ep1cm1n10n123@gmail.com>
 * @ingroup drv_psvr2
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <xrt/xrt_defines.h>
#include <xrt/xrt_byte_order.h>
#include "xrt/xrt_device.h"
#include "xrt/xrt_prober.h"
#include "xrt/xrt_tracking.h"
#include "tracking/t_constellation.h"
#include "psvr2_function_button.h"

#include "os/os_threading.h"
#include "os/os_time.h"

#include "math/m_api.h"
#include "math/m_clock_tracking.h"
#include "math/m_mathinclude.h"
#include "math/m_relation_history.h"
#include "math/m_filter_one_euro.h"
#include "math/m_filter_fifo.h"

#include "util/u_misc.h"
#include "util/u_debug.h"
#include "util/u_device.h"
#include "util/u_distortion_mesh.h"
#include "util/u_frame.h"
#include "util/u_logging.h"
#include "util/u_sink.h"
#include "util/u_time.h"
#include "util/u_trace_marker.h"
#include "util/u_var.h"
#include "util/u_debug.h"

#include "psvr2_protocol.h"
#include "psvr2_interface.h"
#include "psvr2_linear_prediction.h"
#include "psvr2_continuity_prediction.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <libusb.h>

#ifdef XRT_OS_OSX
/*
 * Diagnostic clock filter for the macOS PSVR2 path.
 *
 * m_clock_offset_a2b() is intentionally a simple exponential filter and its
 * documentation says it expects low delay and small jitter. Camera mode 4 on
 * macOS can heavily delay the libusb event loop: the camera VTS itself remains
 * precise, while the host-side observation time can move by hundreds of
 * milliseconds. Feeding those delayed observations into the normal exponential
 * filter moves hw2mono_vts and therefore makes camera exposure timestamps
 * jitter/backtrack even though the hardware clock is stable.
 *
 * With PSVR2_ROBUST_CLOCK=1, PSVR2 translation units use a minimum-delay style
 * scalar filter instead: lower host-minus-device offsets are accepted
 * immediately (they represent a less delayed observation), while movement
 * toward larger offsets is limited to 2.5us per sample so queued USB work cannot
 * drag the clock mapping around. This is deliberately env-gated for diagnosis.
 *
 * At the 2 kHz IMU rate 2.5us per sample still lets the offset climb 5 ms per
 * second, so USB delays lasting a few hundred milliseconds under CPU load leak
 * into camera exposure timestamps. PSVR2_ROBUST_CLOCK_MAX_PPM > 0 instead caps the
 * upward movement at that clock drift rate (the headset and host clocks differ
 * by ~20 ppm).
 */
static inline double
psvr2_robust_clock_max_ppm(void)
{
	static double ppm = -1.0;
	if (ppm < 0.0) {
		const char *value = getenv("PSVR2_ROBUST_CLOCK_MAX_PPM");
		ppm = value != NULL ? atof(value) : 0.0;
		if (ppm < 0.0) {
			ppm = 0.0;
		}
		if (ppm > 0.0) {
			fprintf(stderr,
			        "psvr2: PSVR2_ROBUST_CLOCK_MAX_PPM=%.1f caps upward hardware clock offset drift\n",
			        ppm);
		}
	}
	return ppm;
}

static inline bool
psvr2_robust_clock_enabled(void)
{
	static int enabled = -1;
	if (enabled < 0) {
		const char *value = getenv("PSVR2_ROBUST_CLOCK");
		enabled = value != NULL && value[0] != '\0' && strcmp(value, "0") != 0 && strcmp(value, "false") != 0 &&
		          strcmp(value, "FALSE") != 0;
		if (enabled) {
			fprintf(stderr,
			        "psvr2: PSVR2_ROBUST_CLOCK=1 enabled; using minimum-delay hardware clock filtering on "
			        "macOS\n");
		}
	}
	return enabled != 0;
}

static inline timepoint_ns
psvr2_clock_offset_a2b_macos(float freq, timepoint_ns a, timepoint_ns b, time_duration_ns *inout_a2b)
{
	if (!psvr2_robust_clock_enabled()) {
		return m_clock_offset_a2b(freq, a, b, inout_a2b);
	}

	const time_duration_ns got_a2b = b - a;
	const time_duration_ns old_a2b = *inout_a2b;
	time_duration_ns new_a2b = got_a2b;

	if (old_a2b != 0) {
		if (got_a2b < old_a2b) {
			/* Lower skew means a lower-latency observation: take it immediately. */
			new_a2b = got_a2b;
		} else {
			/* Permit real clock drift, but do not follow USB queueing latency. */
			const double max_ppm = psvr2_robust_clock_max_ppm();
			const time_duration_ns max_upward_step_ns =
			    max_ppm > 0.0 ? MAX((time_duration_ns)(1e9 / freq * max_ppm * 1e-6), 1) : 2500;
			const time_duration_ns delta = got_a2b - old_a2b;
			new_a2b = old_a2b + MIN(delta, max_upward_step_ns);
		}
	}

	*inout_a2b = new_a2b;
	return a + new_a2b;
}

/* psvr2.c includes this header before its m_clock_offset_a2b() call sites. */
#define m_clock_offset_a2b(...) psvr2_clock_offset_a2b_macos(__VA_ARGS__)
#endif

#define NUM_CAM_XFERS 1

#define PSVR2_TRACE(p, ...) U_LOG_XDEV_IFL_T(&p->base, p->log_level, __VA_ARGS__)
#define PSVR2_TRACE_HEX(p, data, data_size) U_LOG_XDEV_IFL_T_HEX(&p->base, p->log_level, data, data_size)
#define PSVR2_DEBUG(p, ...) U_LOG_XDEV_IFL_D(&p->base, p->log_level, __VA_ARGS__)
#define PSVR2_DEBUG_HEX(p, data, data_size) U_LOG_XDEV_IFL_D_HEX(&p->base, p->log_level, data, data_size)
#define PSVR2_ERROR(p, ...) U_LOG_XDEV_IFL_E(&p->base, p->log_level, __VA_ARGS__)
#define PSVR2_WARN(p, ...) U_LOG_XDEV_IFL_W(&p->base, p->log_level, __VA_ARGS__)
#define PSVR2_INFO(p, ...) U_LOG_XDEV_IFL_I(&p->base, p->log_level, __VA_ARGS__)

#define TIMESTAMP_SAMPLES 100

struct imu_record
{
	uint32_t vts_us;
	int16_t accel[3];
	int16_t gyro[3];
	uint16_t dp_frame_cnt;
	uint16_t dp_line_cnt;
	uint16_t imu_ts_us;
	uint16_t status;
};

struct psvr2_et_eye_data
{
	bool gaze_point_valid;
	// gaze point in meters
	struct xrt_vec3 gaze_point;

	bool gaze_direction_valid;
	// gaze direction (normalized vector)
	struct xrt_vec3 gaze_direction;

	struct m_filter_euro_vec3 gaze_direction_filter;
	struct xrt_vec3 filtered_gaze_direction;

	// whether the pupil diameter is valid
	bool pupil_diameter_valid;
	// pupil diameter in meters
	float pupil_diameter;

	bool unk_float_2_valid;
	struct xrt_vec2 unk_float_2;

	bool unk_float_4_valid;
	struct xrt_vec2 unk_float_4;

	// whether the blink state is valid
	bool blink_valid;
	// whether the user is blinking
	bool blink;

	float blink_interp;
};

struct psvr2_et_combined_data
{
	bool gaze_point_valid;
	// gaze point in meters
	struct xrt_vec3 gaze_point;

	bool gaze_direction_valid;
	// gaze direction (normalized vector)
	struct xrt_vec3 gaze_direction;

	struct m_filter_euro_vec3 gaze_direction_filter;
	struct xrt_vec3 filtered_gaze_direction;

	bool is_valid;

	bool unk_float_8_valid;
	float unk_float_8;

	bool unk_float3_pair_valid;
	struct xrt_vec3 unk_float_12;
	struct xrt_vec3 unk_float_15;
	struct xrt_vec3 unk_float_18;
};

#include "psvr2_eye_fit.h"

struct psvr2_et_data
{
	struct os_thread_helper eye_tracking_thread;

	//! Whether eye tracking is currently enabled
	bool want_enabled;
	bool force_enable;

	//! Whether the eye tracking enable command has been sent
	bool enabled;

	struct m_relation_history *gaze_relation_history;

	struct os_mutex data_mutex;
	bool data_mutex_created;

	struct psvr2_eye_fit eye_fit;
	int64_t eye_fit_updated_ns;

	struct psvr2_et_eye_data eyes[2];
	struct psvr2_et_combined_data combined;

	bool processed_sample_packet;
	bool calibration_loaded;
	bool user_calibration_loaded;
	float user_yaw_gain;
	float user_yaw_offset_deg;
	float user_pitch_gain;
	float user_pitch_offset_deg;
	uint64_t packet_count;
	uint64_t valid_combined_gaze_count;

	uint32_t last_remote_report_sample_time_us;
	timepoint_ns last_remote_report_sample_time_ns;

	bool unk_float_4_valid;
	float unk_float_4;

	bool unk_float_5_valid;
	float unk_float_5;
};

/*!
 * PSVR2 HMD device
 *
 * @implements xrt_device
 */
struct psvr2_hmd
{
	struct xrt_device base;

	struct xrt_pose pose;

	enum u_logging_level log_level;

	struct os_mutex data_lock;
#ifdef XRT_OS_OSX
	struct psvr2_tracking_share *tracking_share;
	int64_t tracking_imu_received_ns, tracking_imu_estimated_ns, tracking_slam_received_ns;
#endif
	bool data_lock_initialized;

	/* Device status */
	uint8_t dprx_status;               //< DisplayPort receiver status
	xrt_atomic_s32_t proximity_sensor; //< Atomic state for whether the proximity sensor is triggered
	bool function_button;              //< Boolean state for whether the function button is pressed
	struct psvr2_function_button_gesture function_button_gesture;

	bool ipd_updated; //< Whether the IPD has been updated, and an HMD info refresh is needed
	uint8_t ipd_mm;   //< IPD dial value in mm, from 59 to 72mm

	bool camera_enable;                 //< Whether the camera is enabled
	enum psvr2_camera_mode camera_mode; //< The current camera mode
	struct u_var_button camera_enable_btn;
	struct u_var_button camera_mode_btn;

	struct u_var_button brightness_btn;
	float brightness;

	/* IMU input data */
	uint32_t last_imu_vts_us;   //< Last VTS timestamp, in microseconds
	uint16_t last_imu_ts;       //< Last IMU timestamp, in microseconds
	struct xrt_vec3 last_gyro;  //< Last gyro reading, in rad/s
	struct xrt_vec3 last_accel; //< Last accel reading, in m/s²

	/* SLAM input data */
	uint32_t last_slam_vts_us;      //< Last slam timestamp, in microseconds
	struct xrt_pose last_slam_pose; //< Last SLAM pose reading

	struct xrt_pose slam_correction_pose;
	struct u_var_button slam_correction_set_btn;
	struct u_var_button slam_correction_reset_btn;

	struct xrt_pose T_imu_head; //< Constant transform from SLAM tracker pose to head pose

	/* Optional compatibility recenter: first valid HMD pose becomes
	 * x=0, z=0, y=1.6m with its initial yaw facing OpenXR -Z. */
	bool recenter_on_first_pose;
	bool recenter_initialized;
	struct xrt_pose recenter_transform;

	/* Display parameters */
	struct u_device_simple_info info;

	/* Camera debug sinks */
	struct u_sink_debug debug_sinks[4];
	struct psvr2_camera_diagnostics camera_diagnostics;
	struct t_timing_event_source camera_timing_source;
	struct t_timing_event_sink *camera_timing_sinks[2];
	struct xrt_frame_sink *camera_frame_sinks[4];
	//! Frame pushes to camera_frame_sinks running outside data_lock; clearing the sinks waits for them.
	uint32_t camera_frame_pushes_in_flight;
	//! Run first in destroy, while every other device still exists (psvr2_set_teardown_hook).
	void (*teardown_hook)(void *data);
	void *teardown_hook_data;
	//! Replay mode: head pose comes from this device (psvr2_set_replay_head); gaze is reported untracked.
	struct xrt_device *replay_head;
	uint32_t last_camera_event_vts_us;
	uint32_t last_camera_event_sequence;

	/* Optional consumers for the two 640x640 passthrough camera views.
	 * Lifetime is owned by the caller, following the WMR camera sink pattern. */
	struct xrt_frame_sink *passthrough_sinks[2];
	//! Mode-4 conversion/pushes outside data_lock; detach drains these before freeing sinks.
	uint32_t mode4_passthrough_pushes_in_flight;
	//! True while a compositor passthrough consumer is actively displaying camera frames.
	bool passthrough_demand;

	/* USB communication */
	libusb_context *ctx;
	libusb_device_handle *dev;
	/* Optional USB streams. auxiliary_streams_enabled retains the historical
	 * all-streams switch; camera and gaze can now be enabled independently. */
	bool auxiliary_streams_enabled;
	//! LED detector stream (interface 8) open: with the auxiliary streams, or PSVR2_LED_DETECTOR_RECORD alone.
	bool led_detector_enabled;
	//! PSVR2_LED_DETECTOR_RECORD output (a FILE *), written from the LED detector transfer callback only.
	void *led_detector_record;
	uint64_t led_detector_packets;
	/*!
	 * PSVR2_LED_DETECTOR_BLOBS: the headset's own LED detections, pushed per camera as blob observations in place
	 * of blob detection on the camera images. Sinks and the in-flight count are guarded by data_lock.
	 */
	bool led_detector_blobs;
	struct t_blob_sink *led_detector_blob_sinks[4];
	uint32_t led_detector_pushes_in_flight;
	/*!
	 * The detector's device time minus the camera VTS of the same exposure, in µs: learned from camera frames
	 * while they stream, otherwise PSVR2_LED_DETECTOR_VTS_OFFSET_US. Guarded by data_lock.
	 */
	int32_t led_detector_vts_offset_us;
	//! Device times of the latest detector packets, to pair with camera frames that arrive later.
	uint32_t led_detector_recent_vts_us[8];
	uint32_t led_detector_recent_next;
	//! Last camera frame arrival, to tell whether camera exposure events are flowing.
	timepoint_ns last_camera_frame_ns;
	uint32_t last_led_detector_event_vts_us;
	uint32_t last_led_detector_event_counter;

	/*!
	 * PSVR2_LATENCY_DIAG: arrival time minus exposure time, in µs, for the two mode-4 camera transfers (camera
	 * sets 4 and 5) and the LED detector stream, logged as percentiles every 5 s (LATENCY_DIAG). Guarded by
	 * data_lock.
	 */
	struct
	{
		bool enabled;
		int64_t window_start_ns;
		uint32_t count[4];
		int32_t us[4][1024];
	} latency_diag;
	bool camera_streams_enabled;
	bool gaze_streams_enabled;

	/* Expose the PSVR2 SLAM origin as an OpenXR stage space. This is opt-in
	 * until we have a persisted Sony play-area/floor calibration. */
	bool stage_space_enabled;

	struct os_thread_helper usb_thread;
	int usb_complete;
	int usb_active_xfers;
	bool usb_transfers_drained;

	/* Status report */
	struct libusb_transfer *status_xfer;
	/* SLAM (bulk) transfer */
	struct libusb_transfer *slam_xfer;
	/* Camera (bulk) transfers */
	struct libusb_transfer *camera_xfers[NUM_CAM_XFERS];
	/* LD EP9 (bulk) transfer */
	struct libusb_transfer *led_detector_xfer;
	/* RP EP10 (bulk) transfer */
	struct libusb_transfer *relocalizer_xfer;
	/* VD EP11 (bulk) transfer */
	struct libusb_transfer *vd_xfer;
	/* Gaze transfer */
	struct libusb_transfer *gaze_xfer;

	/* Distortion calibration parameters, to be used with
	 * psvr2_compute_distortion_asymmetric. Very specific to
	 * PS VR2. */
	float distortion_calibration[8];

	/* Timing data */
	int timestamp_samples;

	timepoint_ns last_imu_vts_ns;
	timepoint_ns last_slam_vts_ns;
	timepoint_ns system_zero_ns;
	timepoint_ns last_imu_ns;

	time_duration_ns hw2mono_vts;
	time_duration_ns hw2mono_imu;

	/* Tracking state */
	struct m_relation_history *slam_relation_history;
	struct m_ff_vec3_f32 *ff_gyro;
	struct psvr2_continuity_prediction continuity_prediction;
	struct psvr2_continuity_params continuity_params;
	bool continuity_prediction_enabled;
	struct psvr2_linear_prediction linear_prediction;
	struct psvr2_linear_prediction_params linear_prediction_params;
	bool acceleration_prediction_enabled;
	struct xrt_vec3 filtered_linear_velocity;
	bool filtered_linear_velocity_initialized;
	uint64_t timing_query_count;
	time_duration_ns timing_prediction_total_ns;
	time_duration_ns timing_imu_after_slam_total_ns;
	time_duration_ns timing_prediction_after_imu_total_ns;

	/* Eye State */
	bool eye_feature_enabled;
	bool face_feature_enabled;

	struct psvr2_et_data et_data;
};

/// Casting helper function
static inline struct psvr2_hmd *
psvr2_hmd(struct xrt_device *xdev)
{
	return (struct psvr2_hmd *)xdev;
}

enum psvr2_hmd_input_name
{
	PSVR2_HMD_INPUT_HEAD_POSE,
	PSVR2_HMD_INPUT_HEAD_DETECT,
	PSVR2_HMD_INPUT_FUNCTION_BUTTON,
	PSVR2_HMD_INPUT_EYE_GAZE_POSE,
	PSVR2_HMD_INPUT_FB_FACE_TRACKING2_VISUAL,
	PSVR2_HMD_INPUT_HTC_EYE_FACE_TRACKING,
	PSVR2_HMD_INPUT_ANDROID_FACE_TRACKING,
	PSVR2_HMD_INPUT_COUNT,
};

void
psvr2_compute_distortion_asymmetric(
    float *calibration, struct xrt_uv_triplet *distCoords, int eEye, float fU, float fV);

/*!
 * Outline of the part of an eye's image that the panel reads, in the image's
 * coordinates (0 to 1, v down), as @p count points around @p out_centre in
 * order of increasing angle. @p max_r2 limits the panel to that squared lens
 * radius (the distortion table covers up to 1; 0 or less means the whole
 * panel). @p margin grows the outline by that fraction of its radius. Returns
 * false if the calibration cannot give an outline.
 */
bool
psvr2_visibility_outline(const float *calibration,
                         int eEye,
                         float max_r2,
                         float margin,
                         uint32_t count,
                         struct xrt_vec2 *out_centre,
                         struct xrt_vec2 *out_outline);

bool
psvr2_usb_xfer_continue(struct libusb_transfer *xfer, const char *type);

bool
send_psvr2_control(struct psvr2_hmd *hmd, uint16_t report_id, uint8_t subcmd, uint8_t *pkt_data, uint32_t pkt_len);

//! Stop the eye-tracking control thread, call while USB transfers still work.
void
psvr2_stop_et_thread(struct psvr2_hmd *hmd);

//! Free the eye-tracking data, call only after the USB thread has stopped.
void
psvr2_free_et_data(struct psvr2_hmd *hmd);

int
psvr2_start_gaze_tracking(struct psvr2_hmd *hmd);

xrt_result_t
psvr2_get_face_tracking(struct xrt_device *xdev,
                        enum xrt_input_name facial_expression_type,
                        int64_t at_timestamp_ns,
                        struct xrt_facial_expression_set *out_value);

xrt_result_t
psvr2_set_passthrough_sinks(struct xrt_device *xdev, struct xrt_frame_sink *left, struct xrt_frame_sink *right);

xrt_result_t
psvr2_set_passthrough_active(struct xrt_device *xdev, bool active);

//! Whether the LED detector stream, not the camera frames, announces exposures for Sense LED timing.
//! True with PSVR2_LED_DETECTOR_BLOBS in any camera mode other than 4. Caller holds data_lock.
bool
psvr2_led_detector_owns_exposure_timing(const struct psvr2_hmd *hmd);

//! Internal camera delivery path, also exercised with synthetic packets by driver tests.
void
psvr2_push_mode4_passthrough(struct psvr2_hmd *hmd,
                             uint32_t camera_set,
                             const uint8_t *source,
                             size_t source_size,
                             int64_t timestamp_ns,
                             uint32_t device_us,
                             uint32_t sequence);

#ifdef __cplusplus
}
#endif
