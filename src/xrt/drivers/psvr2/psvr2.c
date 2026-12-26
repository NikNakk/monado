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

#include "xrt/xrt_device.h"
#include "xrt/xrt_prober.h"
#include "xrt/xrt_tracking.h"

#include "os/os_threading.h"
#include "os/os_time.h"

#include "math/m_api.h"
#include "math/m_clock_tracking.h"
#include "math/m_mathinclude.h"
#include "math/m_relation_history.h"
#include "math/m_vec3.h"
#include "math/m_space.h"

#include "tracking/t_dead_reckoning.h"
#include "psvr2_tracking_share.h"
#include "psvr2_mode4_passthrough.h"

#include "util/u_misc.h"
#include "util/u_debug.h"
#include "util/u_timing_trace.h"
#include "util/u_device.h"
#include "util/u_distortion_mesh.h"
#include "util/u_frame.h"
#include "util/u_logging.h"
#include "util/u_sink.h"
#include "util/u_time.h"
#include "util/u_trace_marker.h"
#include "util/u_tracking_origin.h"
#include "util/u_var.h"
#include "util/u_visibility_mask.h"
#include "util/u_debug.h"

#include <assert.h>
#include <inttypes.h>
#include <libusb.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef XRT_OS_OSX
#include <unistd.h>
#endif

#include "psvr2.h"


/*
 *
 * Structs and defines.
 *
 */

// @todo Once clang format is updated in CI, remove this
// clang-format off
#define SLAM_POSE_CORRECTION {.orientation = {.x = 0, .y = 0, .z = sqrt(2) / 2, .w = sqrt(2) / 2}}
// clang-format on

DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_default_brightness, "PSVR2_DEFAULT_BRIGHTNESS", 1.0f)
// Hidden-area mask from the lens distortion; off gives Monado's default corner triangles.
#ifdef XRT_OS_OSX
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_visibility_mask, "PSVR2_VISIBILITY_MASK", false)
#else
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_visibility_mask, "PSVR2_VISIBILITY_MASK", true)
#endif
// Squared lens radius the mask keeps; 0 keeps the whole panel. The distortion table ends at 1, so the
// default hides only the panel corners beyond it.
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_visibility_mask_r2, "PSVR2_VISIBILITY_MASK_R2", 1.0f)
// Extra room around the visible area, as a fraction of its radius, for reprojection.
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_visibility_mask_margin, "PSVR2_VISIBILITY_MASK_MARGIN", 0.03f)

DEBUG_GET_ONCE_LOG_OPTION(psvr2_log, "PSVR2_LOG", U_LOGGING_WARN)
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_timing_log, "PSVR2_TIMING_LOG", false)
#if defined(XRT_OS_OSX) && defined(XRT_FEATURE_MACOS_TIMING_DIAGNOSTICS)
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_timing_trace, "PSVR2_TIMING_TRACE", false)
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_driver_timing_trace, "PSVR2_DRIVER_TIMING_TRACE", true)
#endif
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_linear_velocity_alpha, "PSVR2_LINEAR_VELOCITY_ALPHA", 0.25f)

/*
 * Bounded-acceleration and continuity prediction have only been validated on
 * macOS, so other platforms keep them opt-in.
 */
#ifdef XRT_OS_OSX
#define PSVR2_PREDICTION_EXTRAS_DEFAULT true
#else
#define PSVR2_PREDICTION_EXTRAS_DEFAULT false
#endif

DEBUG_GET_ONCE_BOOL_OPTION(psvr2_continuity_prediction, "PSVR2_CONTINUITY_PREDICTION", PSVR2_PREDICTION_EXTRAS_DEFAULT)
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_continuity_tau_ms, "PSVR2_CONTINUITY_TAU_MS", 4.0f)
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_continuity_limit_mm, "PSVR2_CONTINUITY_LIMIT_MM", 7.5f)
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_acceleration_prediction,
                           "PSVR2_ACCELERATION_PREDICTION",
                           PSVR2_PREDICTION_EXTRAS_DEFAULT)
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_recenter_on_first_pose, "PSVR2_RECENTER_ON_FIRST_POSE", false)
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_recenter_eye_height_m, "PSVR2_RECENTER_EYE_HEIGHT_M", 1.6f)

/*
 * PSVR2 SLAM normally updates at about 60 Hz. If it has not produced a pose
 * for half a second, stop extrapolating it and report the last pose as valid
 * but no longer actively tracked.
 */
#define PSVR2_SLAM_STALE_NS (500 * U_TIME_1MS_IN_NS)
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_acceleration_alpha, "PSVR2_ACCELERATION_ALPHA", 0.25f)
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_acceleration_gain, "PSVR2_ACCELERATION_GAIN", 0.5f)
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_acceleration_limit, "PSVR2_ACCELERATION_LIMIT", 2.0f)
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_acceleration_min_speed, "PSVR2_ACCELERATION_MIN_SPEED", 0.01f)
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_acceleration_horizon_ms, "PSVR2_ACCELERATION_HORIZON_MS", 90.0f)
DEBUG_GET_ONCE_NUM_OPTION(psvr2_camera_mode, "PSVR2_CAMERA_MODE", -1)

#define PSVR2_MODE4_ACTIVE_IMAGE_WIDTH 508

static float
psvr2_prediction_parameter(float value, float fallback, float minimum, float maximum)
{
	return isfinite(value) ? fminf(maximum, fmaxf(minimum, value)) : fallback;
}

static struct psvr2_hmd *
psvr2_from_timing_source(struct t_timing_event_source *source)
{
	return container_of(source, struct psvr2_hmd, camera_timing_source);
}

static int
psvr2_timing_source_add_sink(struct t_timing_event_source *source, struct t_timing_event_sink *sink)
{
	struct psvr2_hmd *hmd = psvr2_from_timing_source(source);
	os_mutex_lock(&hmd->data_lock);
	for (size_t i = 0; i < ARRAY_SIZE(hmd->camera_timing_sinks); i++) {
		if (hmd->camera_timing_sinks[i] == sink) {
			os_mutex_unlock(&hmd->data_lock);
			return 0;
		}
		if (hmd->camera_timing_sinks[i] == NULL) {
			hmd->camera_timing_sinks[i] = sink;
			os_mutex_unlock(&hmd->data_lock);
			return 0;
		}
	}
	os_mutex_unlock(&hmd->data_lock);
	return -1;
}

static void
psvr2_timing_source_remove_sink(struct t_timing_event_source *source, struct t_timing_event_sink *sink)
{
	struct psvr2_hmd *hmd = psvr2_from_timing_source(source);
	os_mutex_lock(&hmd->data_lock);
	for (size_t i = 0; i < ARRAY_SIZE(hmd->camera_timing_sinks); i++) {
		if (hmd->camera_timing_sinks[i] == sink) {
			hmd->camera_timing_sinks[i] = NULL;
		}
	}
	os_mutex_unlock(&hmd->data_lock);
}

#if defined(XRT_OS_OSX) && defined(XRT_FEATURE_MACOS_TIMING_DIAGNOSTICS)
#define PSVR2_PENDING_HORIZON_PREDICTIONS 256

struct psvr2_pending_horizon_prediction
{
	bool valid;
	uint64_t sequence;
	timepoint_ns query_host_ns;
	timepoint_ns source_slam_vts_ns;
	timepoint_ns target_vts_ns;
	struct xrt_vec3 source_position;
	struct xrt_vec3 raw_velocity;
	struct xrt_vec3 filtered_velocity;
	struct xrt_vec3 raw_predicted_position;
	struct xrt_vec3 filtered_predicted_position;
	struct xrt_vec3 acceleration_predicted_position;
	struct xrt_vec3 acceleration;
	bool acceleration_applied;
	bool acceleration_enabled;
	struct xrt_vec3 returned_position;
	struct xrt_vec3 continuity_position;
	bool continuity_enabled;
	struct psvr2_continuity_params continuity_params;
	timepoint_ns continuity_source_host_ns;
	struct psvr2_linear_prediction_params acceleration_params;
};

struct psvr2_timing_trace_state
{
	bool attempted;
	FILE *imu;
	FILE *slam;
	FILE *pose;
	FILE *prediction;
	FILE *horizon;
	uint64_t imu_rows;
	uint64_t slam_rows;
	uint64_t pose_rows;
	uint64_t prediction_rows;
	uint64_t horizon_rows;
	uint64_t horizon_sequence;
	uint32_t horizon_next_slot;
	struct psvr2_pending_horizon_prediction horizon_pending[PSVR2_PENDING_HORIZON_PREDICTIONS];
	atomic_uint_fast32_t last_dp_scanout;
};

static struct psvr2_timing_trace_state g_psvr2_timing_trace;

static FILE *
psvr2_timing_trace_open_file(const char *suffix, const char *header)
{
	// At 2 kHz, raw IMU CSVs can exceed 16 MiB during a one-minute capture.
	size_t buffer_size =
	    u_timing_trace_fully_buffered() && strcmp(suffix, "imu") == 0 ? 64u * 1024u * 1024u : 64u * 1024u;
	FILE *file = u_timing_trace_open(suffix, buffer_size);
	if (file == NULL) {
		return NULL;
	}
	fputs(header, file);
	fputc('\n', file);
	if (!u_timing_trace_fully_buffered()) {
		fflush(file);
	}
	return file;
}

static void
psvr2_timing_trace_open(void)
{
	if (g_psvr2_timing_trace.attempted || !debug_get_bool_option_psvr2_timing_trace() ||
	    !debug_get_bool_option_psvr2_driver_timing_trace()) {
		return;
	}
	g_psvr2_timing_trace.attempted = true;

	g_psvr2_timing_trace.imu = psvr2_timing_trace_open_file(
	    "imu",
	    "host_estimated_sample_ns,vts_ns,imu_ns,vts_mapped_host_ns,imu_mapped_host_ns,vts_us,imu_ts_us,"
	    "dp_frame_cnt,dp_line_cnt,status,hw2mono_vts_ns,hw2mono_imu_ns,gyro_x,gyro_y,gyro_z,accel_x,accel_y,"
	    "accel_z,host_callback_ns");
	g_psvr2_timing_trace.slam = psvr2_timing_trace_open_file(
	    "slam",
	    "host_received_ns,slam_vts_ns,slam_mapped_host_ns,latest_imu_vts_ns,latest_imu_mapped_host_ns,"
	    "dp_frame_cnt,dp_line_cnt,raw_pos_x,raw_pos_y,raw_pos_z,raw_qw,raw_qx,raw_qy,raw_qz,corrected_pos_x,"
	    "corrected_pos_y,corrected_pos_z,corrected_qw,corrected_qx,corrected_qy,corrected_qz,linvel_x,linvel_y,"
	    "linvel_z,angvel_x,angvel_y,angvel_z,relation_flags");
	g_psvr2_timing_trace.pose = psvr2_timing_trace_open_file(
	    "pose",
	    "host_query_ns,requested_host_ns,requested_vts_ns,latest_slam_vts_ns,latest_imu_vts_ns,hw2mono_vts_ns,"
	    "dp_frame_cnt,dp_line_cnt,pos_x,pos_y,pos_z,qw,qx,qy,qz,linvel_x,linvel_y,linvel_z,angvel_x,angvel_y,"
	    "angvel_z,relation_flags");
	g_psvr2_timing_trace.prediction = psvr2_timing_trace_open_file(
	    "prediction",
	    "slam_vts_ns,dt_ns,actual_x,actual_y,actual_z,predicted_x,predicted_y,predicted_z,error_x,error_y,error_z,"
	    "error_mm,error_along_mm,prior_vel_x,prior_vel_y,prior_vel_z,estimated_vel_x,estimated_vel_y,estimated_vel_"
	    "z,"
	    "filtered_vel_x,filtered_vel_y,filtered_vel_z,filter_alpha,filter_enabled");
	g_psvr2_timing_trace.horizon = psvr2_timing_trace_open_file(
	    "horizon",
	    "sequence,query_host_ns,source_slam_vts_ns,target_vts_ns,horizon_ns,score_slam_vts_ns,"
	    "actual_x,actual_y,actual_z,raw_pred_x,raw_pred_y,raw_pred_z,filtered_pred_x,filtered_pred_y,filtered_pred_"
	    "z,"
	    "raw_error_mm,filtered_error_mm,raw_along_mm,filtered_along_mm,source_x,source_y,source_z,"
	    "raw_vel_x,raw_vel_y,raw_vel_z,filtered_vel_x,filtered_vel_y,filtered_vel_z,filter_alpha,filter_enabled,"
	    "accel_pred_x,accel_pred_y,accel_pred_z,accel_error_mm,accel_along_mm,accel_x,accel_y,accel_z,"
	    "accel_applied,accel_enabled,accel_alpha,accel_gain,accel_limit,accel_min_speed,accel_horizon_ms,"
	    "returned_pred_x,returned_pred_y,returned_pred_z,returned_error_mm,returned_along_mm,full_linear_horizon_"
	    "enabled,"
	    "continuity_pred_x,continuity_pred_y,continuity_pred_z,continuity_error_mm,continuity_along_mm,"
	    "continuity_enabled,continuity_tau_ms,continuity_limit_mm,continuity_source_host_ns");
}

static void
psvr2_timing_trace_close(void)
{
	FILE *files[] = {g_psvr2_timing_trace.imu, g_psvr2_timing_trace.slam, g_psvr2_timing_trace.pose,
	                 g_psvr2_timing_trace.prediction, g_psvr2_timing_trace.horizon};
	for (size_t i = 0; i < 5; i++) {
		if (files[i] != NULL) {
			fflush(files[i]);
			fclose(files[i]);
		}
	}
	g_psvr2_timing_trace.imu = NULL;
	g_psvr2_timing_trace.slam = NULL;
	g_psvr2_timing_trace.pose = NULL;
	g_psvr2_timing_trace.prediction = NULL;
	g_psvr2_timing_trace.horizon = NULL;
}

static void
psvr2_timing_trace_maybe_flush(FILE *file, uint64_t rows, uint64_t interval)
{
	// Fully buffered captures only flush when the file is closed.
	if (file != NULL && rows % interval == 0 && !u_timing_trace_fully_buffered()) {
		fflush(file);
	}
}

static void
psvr2_timing_trace_store_scanout(uint16_t frame, uint16_t line)
{
	uint32_t packed = ((uint32_t)frame << 16) | (uint32_t)line;
	atomic_store_explicit(&g_psvr2_timing_trace.last_dp_scanout, packed, memory_order_release);
}

static void
psvr2_timing_trace_load_scanout(uint16_t *frame, uint16_t *line)
{
	uint32_t packed = (uint32_t)atomic_load_explicit(&g_psvr2_timing_trace.last_dp_scanout, memory_order_acquire);
	*frame = (uint16_t)(packed >> 16);
	*line = (uint16_t)(packed & 0xffffu);
}

static void
psvr2_timing_trace_imu(struct psvr2_hmd *hmd,
                       const struct imu_record *imu,
                       timepoint_ns estimated_sample_time,
                       timepoint_ns vts_ns,
                       timepoint_ns imu_ns)
{
	psvr2_timing_trace_store_scanout(imu->dp_frame_cnt, imu->dp_line_cnt);
	FILE *file = g_psvr2_timing_trace.imu;
	if (file == NULL) {
		return;
	}

	fprintf(file,
	        "%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%u,%u,%u,%u,%u,%" PRIi64 ",%" PRIi64
	        ",%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%" PRIi64 "\n",
	        (int64_t)estimated_sample_time, (int64_t)vts_ns, (int64_t)imu_ns, (int64_t)(vts_ns + hmd->hw2mono_vts),
	        (int64_t)(imu_ns + hmd->hw2mono_imu), imu->vts_us, imu->imu_ts_us, imu->dp_frame_cnt, imu->dp_line_cnt,
	        imu->status, (int64_t)hmd->hw2mono_vts, (int64_t)hmd->hw2mono_imu, hmd->last_gyro.x, hmd->last_gyro.y,
	        hmd->last_gyro.z, hmd->last_accel.x, hmd->last_accel.y, hmd->last_accel.z,
	        hmd->tracking_imu_received_ns);
	g_psvr2_timing_trace.imu_rows++;
	psvr2_timing_trace_maybe_flush(file, g_psvr2_timing_trace.imu_rows, 2048);
}

static void
psvr2_timing_trace_slam(struct psvr2_hmd *hmd,
                        timepoint_ns received_ns,
                        timepoint_ns vts_ns,
                        const struct xrt_space_relation *relation)
{
	FILE *file = g_psvr2_timing_trace.slam;
	if (file == NULL) {
		return;
	}
	uint16_t dp_frame_cnt = 0;
	uint16_t dp_line_cnt = 0;
	psvr2_timing_trace_load_scanout(&dp_frame_cnt, &dp_line_cnt);

	fprintf(file,
	        "%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64
	        ",%u,%u,"
	        "%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,"
	        "%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%u\n",
	        (int64_t)received_ns, (int64_t)vts_ns, (int64_t)(vts_ns + hmd->hw2mono_vts),
	        (int64_t)hmd->last_imu_vts_ns, (int64_t)(hmd->last_imu_vts_ns + hmd->hw2mono_vts), dp_frame_cnt,
	        dp_line_cnt, hmd->last_slam_pose.position.x, hmd->last_slam_pose.position.y,
	        hmd->last_slam_pose.position.z, hmd->last_slam_pose.orientation.w, hmd->last_slam_pose.orientation.x,
	        hmd->last_slam_pose.orientation.y, hmd->last_slam_pose.orientation.z, hmd->pose.position.x,
	        hmd->pose.position.y, hmd->pose.position.z, hmd->pose.orientation.w, hmd->pose.orientation.x,
	        hmd->pose.orientation.y, hmd->pose.orientation.z, relation->linear_velocity.x,
	        relation->linear_velocity.y, relation->linear_velocity.z, relation->angular_velocity.x,
	        relation->angular_velocity.y, relation->angular_velocity.z, (unsigned int)relation->relation_flags);
	g_psvr2_timing_trace.slam_rows++;
	psvr2_timing_trace_maybe_flush(file, g_psvr2_timing_trace.slam_rows, 256);
}

static void
psvr2_timing_trace_pose(timepoint_ns host_query_ns,
                        timepoint_ns requested_host_ns,
                        timepoint_ns requested_vts_ns,
                        timepoint_ns latest_slam_vts_ns,
                        timepoint_ns latest_imu_vts_ns,
                        time_duration_ns hw2mono_vts,
                        const struct xrt_space_relation *relation)
{
	FILE *file = g_psvr2_timing_trace.pose;
	if (file == NULL) {
		return;
	}
	uint16_t dp_frame_cnt = 0;
	uint16_t dp_line_cnt = 0;
	psvr2_timing_trace_load_scanout(&dp_frame_cnt, &dp_line_cnt);

	fprintf(file,
	        "%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64
	        ",%u,%u,"
	        "%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%u\n",
	        (int64_t)host_query_ns, (int64_t)requested_host_ns, (int64_t)requested_vts_ns,
	        (int64_t)latest_slam_vts_ns, (int64_t)latest_imu_vts_ns, (int64_t)hw2mono_vts, dp_frame_cnt,
	        dp_line_cnt, relation->pose.position.x, relation->pose.position.y, relation->pose.position.z,
	        relation->pose.orientation.w, relation->pose.orientation.x, relation->pose.orientation.y,
	        relation->pose.orientation.z, relation->linear_velocity.x, relation->linear_velocity.y,
	        relation->linear_velocity.z, relation->angular_velocity.x, relation->angular_velocity.y,
	        relation->angular_velocity.z, (unsigned int)relation->relation_flags);
	g_psvr2_timing_trace.pose_rows++;
	psvr2_timing_trace_maybe_flush(file, g_psvr2_timing_trace.pose_rows, 256);
}

static void
psvr2_timing_trace_prediction(struct psvr2_hmd *hmd,
                              timepoint_ns slam_vts_ns,
                              time_duration_ns dt_ns,
                              const struct xrt_vec3 *actual,
                              const struct xrt_vec3 *predicted,
                              const struct xrt_vec3 *prior_velocity,
                              const struct xrt_vec3 *estimated_velocity)
{
	FILE *file = g_psvr2_timing_trace.prediction;
	if (file == NULL) {
		return;
	}
	struct xrt_vec3 error = {actual->x - predicted->x, actual->y - predicted->y, actual->z - predicted->z};
	float error_m = sqrtf(error.x * error.x + error.y * error.y + error.z * error.z);
	float speed = sqrtf(prior_velocity->x * prior_velocity->x + prior_velocity->y * prior_velocity->y +
	                    prior_velocity->z * prior_velocity->z);
	float along_m = 0.0f;
	if (speed > 0.001f) {
		along_m =
		    (error.x * prior_velocity->x + error.y * prior_velocity->y + error.z * prior_velocity->z) / speed;
	}
	float alpha = debug_get_float_option_psvr2_linear_velocity_alpha();
	if (alpha < 0.0f)
		alpha = 0.0f;
	if (alpha > 1.0f)
		alpha = 1.0f;
	fprintf(file,
	        "%" PRIi64 ",%" PRIi64
	        ",%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,"
	        "%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%u\n",
	        (int64_t)slam_vts_ns, (int64_t)dt_ns, actual->x, actual->y, actual->z, predicted->x, predicted->y,
	        predicted->z, error.x, error.y, error.z, error_m * 1000.0f, along_m * 1000.0f, prior_velocity->x,
	        prior_velocity->y, prior_velocity->z, estimated_velocity->x, estimated_velocity->y,
	        estimated_velocity->z, hmd->filtered_linear_velocity.x, hmd->filtered_linear_velocity.y,
	        hmd->filtered_linear_velocity.z, alpha,
	        0u /* filter_enabled: EMA is trace-only; column kept for CSV compatibility */);
	g_psvr2_timing_trace.prediction_rows++;
	psvr2_timing_trace_maybe_flush(file, g_psvr2_timing_trace.prediction_rows, 256);
}

static float
psvr2_vec3_length(const struct xrt_vec3 *v)
{
	return sqrtf(v->x * v->x + v->y * v->y + v->z * v->z);
}

static void
psvr2_timing_trace_enqueue_horizon(struct psvr2_hmd *hmd,
                                   timepoint_ns query_host_ns,
                                   timepoint_ns target_vts_ns,
                                   const struct xrt_vec3 *returned_position)
{
	if (g_psvr2_timing_trace.horizon == NULL) {
		return;
	}
	struct xrt_space_relation latest = XRT_SPACE_RELATION_ZERO;
	timepoint_ns latest_ts = 0;
	if (!m_relation_history_get_latest(hmd->slam_relation_history, &latest_ts, &latest) ||
	    target_vts_ns <= latest_ts) {
		return;
	}
	if ((latest.relation_flags & XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT) == 0) {
		return;
	}

	float dt_s = (float)((double)(target_vts_ns - latest_ts) / 1000000000.0);
	struct xrt_vec3 filtered_velocity =
	    hmd->filtered_linear_velocity_initialized ? hmd->filtered_linear_velocity : latest.linear_velocity;
	struct psvr2_pending_horizon_prediction pending = {
	    .valid = true,
	    .sequence = ++g_psvr2_timing_trace.horizon_sequence,
	    .query_host_ns = query_host_ns,
	    .source_slam_vts_ns = latest_ts,
	    .target_vts_ns = target_vts_ns,
	    .source_position = latest.pose.position,
	    .raw_velocity = latest.linear_velocity,
	    .filtered_velocity = filtered_velocity,
	    .raw_predicted_position =
	        {
	            latest.pose.position.x + latest.linear_velocity.x * dt_s,
	            latest.pose.position.y + latest.linear_velocity.y * dt_s,
	            latest.pose.position.z + latest.linear_velocity.z * dt_s,
	        },
	    .filtered_predicted_position =
	        {
	            latest.pose.position.x + filtered_velocity.x * dt_s,
	            latest.pose.position.y + filtered_velocity.y * dt_s,
	            latest.pose.position.z + filtered_velocity.z * dt_s,
	        },
	};
	pending.acceleration_predicted_position = pending.raw_predicted_position;
	struct xrt_vec3 acceleration_velocity = latest.linear_velocity;
	pending.acceleration_applied =
	    hmd->linear_prediction.timestamp_ns == latest_ts &&
	    psvr2_linear_predict(&hmd->linear_prediction, &hmd->linear_prediction_params, target_vts_ns,
	                         &pending.acceleration_predicted_position, &acceleration_velocity);
	pending.continuity_position = pending.acceleration_predicted_position;
	struct xrt_vec3 continuity_velocity = acceleration_velocity;
	if (hmd->continuity_prediction.source_ns == latest_ts) {
		psvr2_continuity_predict(&hmd->continuity_prediction, &hmd->continuity_params, target_vts_ns,
		                         query_host_ns, &pending.continuity_position, &continuity_velocity);
	}
	pending.continuity_enabled = hmd->continuity_prediction_enabled;
	pending.continuity_params = hmd->continuity_params;
	pending.continuity_source_host_ns = hmd->continuity_prediction.received_ns;
	pending.acceleration = hmd->linear_prediction.acceleration;
	pending.acceleration_enabled = hmd->acceleration_prediction_enabled;
	pending.acceleration_params = hmd->linear_prediction_params;
	pending.returned_position = *returned_position;
	uint32_t slot = g_psvr2_timing_trace.horizon_next_slot++ % PSVR2_PENDING_HORIZON_PREDICTIONS;
	g_psvr2_timing_trace.horizon_pending[slot] = pending;
}

static void
psvr2_timing_trace_score_horizon(timepoint_ns previous_slam_vts_ns,
                                 const struct xrt_vec3 *previous_position,
                                 timepoint_ns current_slam_vts_ns,
                                 const struct xrt_vec3 *current_position)
{
	FILE *file = g_psvr2_timing_trace.horizon;
	if (file == NULL || current_slam_vts_ns <= previous_slam_vts_ns) {
		return;
	}

	struct xrt_vec3 segment = {current_position->x - previous_position->x,
	                           current_position->y - previous_position->y,
	                           current_position->z - previous_position->z};
	float segment_length = psvr2_vec3_length(&segment);

	for (uint32_t i = 0; i < PSVR2_PENDING_HORIZON_PREDICTIONS; i++) {
		struct psvr2_pending_horizon_prediction *p = &g_psvr2_timing_trace.horizon_pending[i];
		if (!p->valid || p->target_vts_ns > current_slam_vts_ns) {
			continue;
		}
		if (p->target_vts_ns < previous_slam_vts_ns) {
			p->valid = false;
			continue;
		}

		double fraction = (double)(p->target_vts_ns - previous_slam_vts_ns) /
		                  (double)(current_slam_vts_ns - previous_slam_vts_ns);
		if (fraction < 0.0)
			fraction = 0.0;
		if (fraction > 1.0)
			fraction = 1.0;
		struct xrt_vec3 actual = {
		    previous_position->x + (float)fraction * segment.x,
		    previous_position->y + (float)fraction * segment.y,
		    previous_position->z + (float)fraction * segment.z,
		};
		struct xrt_vec3 raw_error = {actual.x - p->raw_predicted_position.x,
		                             actual.y - p->raw_predicted_position.y,
		                             actual.z - p->raw_predicted_position.z};
		struct xrt_vec3 filtered_error = {actual.x - p->filtered_predicted_position.x,
		                                  actual.y - p->filtered_predicted_position.y,
		                                  actual.z - p->filtered_predicted_position.z};
		struct xrt_vec3 acceleration_error = {actual.x - p->acceleration_predicted_position.x,
		                                      actual.y - p->acceleration_predicted_position.y,
		                                      actual.z - p->acceleration_predicted_position.z};
		struct xrt_vec3 returned_error = {actual.x - p->returned_position.x, actual.y - p->returned_position.y,
		                                  actual.z - p->returned_position.z};
		struct xrt_vec3 continuity_error = {actual.x - p->continuity_position.x,
		                                    actual.y - p->continuity_position.y,
		                                    actual.z - p->continuity_position.z};
		float continuity_along_m = 0.0f;
		float returned_along_m = 0.0f;
		float acceleration_along_m = 0.0f;
		float raw_along_m = 0.0f;
		float filtered_along_m = 0.0f;
		if (segment_length > 0.0001f) {
			continuity_along_m = (continuity_error.x * segment.x + continuity_error.y * segment.y +
			                      continuity_error.z * segment.z) /
			                     segment_length;
			returned_along_m = (returned_error.x * segment.x + returned_error.y * segment.y +
			                    returned_error.z * segment.z) /
			                   segment_length;
			acceleration_along_m = (acceleration_error.x * segment.x + acceleration_error.y * segment.y +
			                        acceleration_error.z * segment.z) /
			                       segment_length;
			raw_along_m = (raw_error.x * segment.x + raw_error.y * segment.y + raw_error.z * segment.z) /
			              segment_length;
			filtered_along_m = (filtered_error.x * segment.x + filtered_error.y * segment.y +
			                    filtered_error.z * segment.z) /
			                   segment_length;
		}
		float alpha = debug_get_float_option_psvr2_linear_velocity_alpha();
		if (alpha < 0.0f)
			alpha = 0.0f;
		if (alpha > 1.0f)
			alpha = 1.0f;
		fprintf(file,
		        "%" PRIu64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64
		        ","
		        "%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,"
		        "%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%u,",
		        p->sequence, (int64_t)p->query_host_ns, (int64_t)p->source_slam_vts_ns,
		        (int64_t)p->target_vts_ns, (int64_t)(p->target_vts_ns - p->source_slam_vts_ns),
		        (int64_t)current_slam_vts_ns, actual.x, actual.y, actual.z, p->raw_predicted_position.x,
		        p->raw_predicted_position.y, p->raw_predicted_position.z, p->filtered_predicted_position.x,
		        p->filtered_predicted_position.y, p->filtered_predicted_position.z,
		        psvr2_vec3_length(&raw_error) * 1000.0f, psvr2_vec3_length(&filtered_error) * 1000.0f,
		        raw_along_m * 1000.0f, filtered_along_m * 1000.0f, p->source_position.x, p->source_position.y,
		        p->source_position.z, p->raw_velocity.x, p->raw_velocity.y, p->raw_velocity.z,
		        p->filtered_velocity.x, p->filtered_velocity.y, p->filtered_velocity.z, alpha,
		        0u /* filter_enabled: EMA is trace-only; column kept for CSV compatibility */);
		fprintf(file, "%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%u,%u,%.9g,%.9g,%.9g,%.9g,%.9g,",
		        p->acceleration_predicted_position.x, p->acceleration_predicted_position.y,
		        p->acceleration_predicted_position.z, psvr2_vec3_length(&acceleration_error) * 1000.0f,
		        acceleration_along_m * 1000.0f, p->acceleration.x, p->acceleration.y, p->acceleration.z,
		        p->acceleration_applied ? 1u : 0u, p->acceleration_enabled ? 1u : 0u,
		        p->acceleration_params.alpha, p->acceleration_params.gain,
		        p->acceleration_params.max_acceleration, p->acceleration_params.min_speed,
		        p->acceleration_params.max_horizon_s * 1000.0f);
		fprintf(file, "%.9g,%.9g,%.9g,%.9g,%.9g,%u,", p->returned_position.x, p->returned_position.y,
		        p->returned_position.z, psvr2_vec3_length(&returned_error) * 1000.0f,
		        returned_along_m * 1000.0f,
		        1u /* full_linear_horizon_enabled: always on; column kept for CSV compatibility */);
		fprintf(file, "%.9g,%.9g,%.9g,%.9g,%.9g,%u,%.9g,%.9g,%" PRIi64 "\n", p->continuity_position.x,
		        p->continuity_position.y, p->continuity_position.z,
		        psvr2_vec3_length(&continuity_error) * 1000.0f, continuity_along_m * 1000.0f,
		        p->continuity_enabled ? 1u : 0u, p->continuity_params.tau_s * 1000.0f,
		        p->continuity_params.limit_m * 1000.0f, (int64_t)p->continuity_source_host_ns);
		g_psvr2_timing_trace.horizon_rows++;
		p->valid = false;
	}
	psvr2_timing_trace_maybe_flush(file, g_psvr2_timing_trace.horizon_rows, 256);
}

#endif

#ifdef XRT_OS_OSX
#define PSVR2_AUXILIARY_STREAMS_DEFAULT false
#else
#define PSVR2_AUXILIARY_STREAMS_DEFAULT true
#endif

DEBUG_GET_ONCE_BOOL_OPTION(psvr2_auxiliary_streams, "PSVR2_AUXILIARY_STREAMS", PSVR2_AUXILIARY_STREAMS_DEFAULT)
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_camera_streams, "PSVR2_CAMERA_STREAMS", false)
DEBUG_GET_ONCE_OPTION(psvr2_led_detector_record, "PSVR2_LED_DETECTOR_RECORD", "")
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_latency_diag, "PSVR2_LATENCY_DIAG", false)
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_led_detector_blobs, "PSVR2_LED_DETECTOR_BLOBS", false)
DEBUG_GET_ONCE_NUM_OPTION(psvr2_led_detector_vts_offset_us, "PSVR2_LED_DETECTOR_VTS_OFFSET_US", 0)
/*
 * Provision the PS VR2 gaze USB interface by default so runtime-owned
 * eye-tracked features can be requested without a startup environment flag.
 * This does not enable the eye tracker: psvr2_begin_feature controls
 * et_data.want_enabled, and the gaze machinery is initialized lazily there.
 */
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_gaze_streams, "PSVR2_GAZE_STREAMS", true)
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_stage_space, "PSVR2_STAGE_SPACE", false)
/*
 * Headset vibration is firmware-gated on stock PS VR2 units. PSVR2Toolkit
 * documents this as requiring a jailbroken headset, so never advertise it by
 * default even though the USB motor command itself is known.
 */
DEBUG_GET_ONCE_BOOL_OPTION(psvr2_headset_haptics, "PSVR2_HEADSET_HAPTICS", false)

static void
psvr2_usb_stop(struct psvr2_hmd *hmd);

static void
psvr2_usb_destroy(struct psvr2_hmd *hmd);

static bool
set_camera_mode(struct psvr2_hmd *hmd, enum psvr2_camera_mode mode);

static void
psvr2_hmd_destroy(struct xrt_device *xdev)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);
	if (hmd->teardown_hook != NULL) {
		hmd->teardown_hook(hmd->teardown_hook_data);
		hmd->teardown_hook = NULL;
	}
	if (hmd->dev != NULL && hmd->camera_enable) {
		(void)set_camera_mode(hmd, PSVR2_CAMERA_MODE_OFF);
		hmd->camera_enable = false;
	}

	// Sends USB control transfers, so stop it while the device is still running.
	psvr2_stop_et_thread(hmd);

	if (hmd->usb_thread.initialized) {
		os_thread_helper_lock(&hmd->usb_thread);
		hmd->usb_complete = 1;
		os_thread_helper_unlock(&hmd->usb_thread);
		os_thread_helper_destroy(&hmd->usb_thread);
	}

	// Gaze packets are written from the USB thread, so free their data only once it has stopped.
	psvr2_free_et_data(hmd);

	if (hmd->usb_transfers_drained) {
		psvr2_usb_destroy(hmd);
	}
	if (hmd->led_detector_record != NULL) {
		fclose(hmd->led_detector_record);
		hmd->led_detector_record = NULL;
		PSVR2_INFO(hmd, "LED detector recording closed after %" PRIu64 " packets", hmd->led_detector_packets);
	}

#if defined(XRT_OS_OSX) && defined(XRT_FEATURE_MACOS_TIMING_DIAGNOSTICS)
	psvr2_timing_trace_close();
#endif

	// @note We appear to be hitting a bug in libusb, so this is commented out
	//       see: https://github.com/libusb/libusb/issues/1605
	// if (hmd->dev != NULL) {
	// 	libusb_close(hmd->dev);
	// }

	if (hmd->ctx != NULL && hmd->usb_transfers_drained) {
		libusb_exit(hmd->ctx);
	}

	// Remove the variable tracking.
	u_var_remove_root(hmd);

	m_ff_vec3_f32_free(&hmd->ff_gyro);
	m_relation_history_destroy(&hmd->slam_relation_history);
	if (hmd->data_lock_initialized) {
		os_mutex_destroy(&hmd->data_lock);
	}
	u_device_free(&hmd->base);
}

static xrt_result_t
psvr2_compute_distortion(struct xrt_device *xdev, uint32_t view, float u, float v, struct xrt_uv_triplet *result)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);

	psvr2_compute_distortion_asymmetric(hmd->distortion_calibration, result, view, u, v);

	return XRT_SUCCESS;
}

static xrt_result_t
psvr2_hmd_update_inputs(struct xrt_device *xdev)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);

	timepoint_ns now = os_monotonic_get_ns();

	int32_t proximity = hmd->proximity_sensor;
	hmd->base.inputs[PSVR2_HMD_INPUT_HEAD_DETECT].value.boolean = proximity;
	hmd->base.inputs[PSVR2_HMD_INPUT_HEAD_DETECT].timestamp = now;

	os_mutex_lock(&hmd->data_lock);
	hmd->base.inputs[PSVR2_HMD_INPUT_FUNCTION_BUTTON].value.boolean = hmd->function_button;
	hmd->base.inputs[PSVR2_HMD_INPUT_FUNCTION_BUTTON].timestamp = now;
	os_mutex_unlock(&hmd->data_lock);

	return XRT_SUCCESS;
}

#ifdef XRT_OS_OSX
static uint64_t
psvr2_get_system_passthrough_toggle_count(struct xrt_device *xdev)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);
	os_mutex_lock(&hmd->data_lock);
	uint64_t count = hmd->function_button_gesture.toggle_count;
	os_mutex_unlock(&hmd->data_lock);
	return count;
}

/* Caller holds data_lock. One publication per USB batch or SLAM record. */
static void
psvr2_publish_tracking_locked(struct psvr2_hmd *hmd)
{
	if (hmd->tracking_share == NULL)
		return;
	struct psvr2_tracking_snapshot snapshot = {0};
	struct psvr2_tracking_state *s = &snapshot.state;
	s->ready = hmd->timestamp_samples >= TIMESTAMP_SAMPLES &&
	           m_relation_history_get_latest(hmd->slam_relation_history, &s->slam_ns, &s->relation);
	s->hw2mono_vts = hmd->hw2mono_vts;
	s->published_ns = os_monotonic_get_ns();
	s->imu_received_ns = hmd->tracking_imu_received_ns;
	s->imu_estimated_ns = hmd->tracking_imu_estimated_ns;
	s->slam_received_ns = hmd->tracking_slam_received_ns;
	s->last_gyro = hmd->last_gyro;
	s->T_imu_head = hmd->T_imu_head;
	s->recenter_transform = hmd->recenter_transform;
	s->recenter_on_first_pose = hmd->recenter_on_first_pose;
	s->recenter_initialized = hmd->recenter_initialized;
	s->ipd_m = hmd->ipd_mm ? hmd->ipd_mm / 1000.0f : hmd->info.lens_horizontal_separation_meters;
	s->linear_prediction = hmd->linear_prediction;
	s->linear_prediction_params = hmd->linear_prediction_params;
	s->continuity_prediction = hmd->continuity_prediction;
	s->continuity_params = hmd->continuity_params;
	s->acceleration_prediction_enabled = hmd->acceleration_prediction_enabled;
	s->continuity_prediction_enabled = hmd->continuity_prediction_enabled;
	for (uint32_t i = 0; i < PSVR2_TRACKING_GYRO_CAPACITY; ++i) {
		if (!m_ff_vec3_f32_get(hmd->ff_gyro, i, &snapshot.gyro[i].value, &snapshot.gyro[i].timestamp_ns))
			break;
		snapshot.gyro_count++;
		// Keep one older sample as well, so the predictor finds the same boundary.
		if ((int64_t)snapshot.gyro[i].timestamp_ns < s->slam_ns)
			break;
	}
	psvr2_tracking_share_publish(hmd->tracking_share, &snapshot);
}

bool
psvr2_set_tracking_share(struct xrt_device *xdev, struct psvr2_tracking_share *share)
{
	if (xdev == NULL || xdev->name != XRT_DEVICE_PSVR2)
		return false;
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);
	os_mutex_lock(&hmd->data_lock);
	hmd->tracking_share = share;
	psvr2_publish_tracking_locked(hmd);
	os_mutex_unlock(&hmd->data_lock);
	return true;
}
#endif

static void
hmd_get_raw_tracker_pose(struct psvr2_hmd *hmd,
                         timepoint_ns at_timestamp_ns,
                         timepoint_ns query_host_ns,
                         struct xrt_space_relation *out_relation)
{
	struct xrt_space_relation latest_relation;
	timepoint_ns latest_relation_ts;
	if (!m_relation_history_get_latest(hmd->slam_relation_history, &latest_relation_ts, &latest_relation)) {
		*out_relation = (struct xrt_space_relation)XRT_SPACE_RELATION_ZERO;
		return;
	}

	if (at_timestamp_ns <= latest_relation_ts) {
		m_relation_history_get(hmd->slam_relation_history, at_timestamp_ns, out_relation);
		return;
	}

	/*
	 * Do not dead-reckon indefinitely from a dead SLAM stream. Convert the
	 * latest hardware-domain SLAM timestamp back to monotonic host time using
	 * the same VTS offset used for pose queries, then clear TRACKED once it is
	 * stale. Keeping VALID preserves the last known pose for applications that
	 * choose to display it while correctly signalling tracking loss.
	 */
	timepoint_ns latest_relation_host_ns = latest_relation_ts + hmd->hw2mono_vts;
	if (latest_relation_host_ns > 0 && query_host_ns > latest_relation_host_ns &&
	    query_host_ns - latest_relation_host_ns > PSVR2_SLAM_STALE_NS) {
		latest_relation.relation_flags = (enum xrt_space_relation_flags)(
		    latest_relation.relation_flags &
		    ~(XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
		      XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT | XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT));
		latest_relation.angular_velocity = (struct xrt_vec3)XRT_VEC3_ZERO;
		latest_relation.linear_velocity = (struct xrt_vec3)XRT_VEC3_ZERO;
		*out_relation = latest_relation;
		return;
	}

	if (debug_get_bool_option_psvr2_timing_log()) {
		uint64_t latest_imu_ts = 0;
		if (m_ff_vec3_f32_get_timestamp(hmd->ff_gyro, 0, &latest_imu_ts)) {
			hmd->timing_query_count++;
			hmd->timing_prediction_total_ns += at_timestamp_ns - latest_relation_ts;
			hmd->timing_imu_after_slam_total_ns += (int64_t)latest_imu_ts - latest_relation_ts;
			hmd->timing_prediction_after_imu_total_ns += at_timestamp_ns - (int64_t)latest_imu_ts;
			if (hmd->timing_query_count == 240) {
				PSVR2_WARN(
				    hmd,
				    "Pose timing: prediction %.3fms after SLAM, latest IMU %.3fms after SLAM, target "
				    "%.3fms after IMU",
				    (double)hmd->timing_prediction_total_ns / 240.0 / 1000000.0,
				    (double)hmd->timing_imu_after_slam_total_ns / 240.0 / 1000000.0,
				    (double)hmd->timing_prediction_after_imu_total_ns / 240.0 / 1000000.0);
				hmd->timing_query_count = 0;
				hmd->timing_prediction_total_ns = 0;
				hmd->timing_imu_after_slam_total_ns = 0;
				hmd->timing_prediction_after_imu_total_ns = 0;
			}
		}
	}

	struct psvr2_tracking_state state = {
	    .relation = latest_relation,
	    .slam_ns = latest_relation_ts,
	    .hw2mono_vts = hmd->hw2mono_vts,
	    .last_gyro = hmd->last_gyro,
	    .linear_prediction = hmd->linear_prediction,
	    .linear_prediction_params = hmd->linear_prediction_params,
	    .continuity_prediction = hmd->continuity_prediction,
	    .continuity_params = hmd->continuity_params,
	    .acceleration_prediction_enabled = hmd->acceleration_prediction_enabled,
	    .continuity_prediction_enabled = hmd->continuity_prediction_enabled,
	};
	psvr2_tracking_predict_raw(&state, hmd->ff_gyro, at_timestamp_ns, query_host_ns, out_relation);
}

static void
psvr2_apply_first_pose_recenter(struct psvr2_hmd *hmd, struct xrt_space_relation *relation)
{
	if (!hmd->recenter_on_first_pose ||
	    (relation->relation_flags &
	     (XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_VALID_BIT)) !=
	        (XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_VALID_BIT)) {
		return;
	}

	struct xrt_pose transform = XRT_POSE_IDENTITY;

	os_mutex_lock(&hmd->data_lock);
	if (!hmd->recenter_initialized) {
		/*
		 * Build a yaw-only correction that makes the first valid HMD forward
		 * direction point along OpenXR -Z. Pitch and roll are intentionally
		 * preserved.
		 */
		struct xrt_vec3 local_forward = {0.0f, 0.0f, -1.0f};
		struct xrt_vec3 first_forward;
		math_quat_rotate_vec3(&relation->pose.orientation, &local_forward, &first_forward);
		first_forward.y = 0.0f;
		float forward_len = sqrtf(first_forward.x * first_forward.x + first_forward.z * first_forward.z);

		if (forward_len > 0.01f) {
			first_forward.x /= forward_len;
			first_forward.z /= forward_len;
			struct xrt_vec3 target_forward = {0.0f, 0.0f, -1.0f};
			math_quat_from_vec_a_to_vec_b(&first_forward, &target_forward,
			                              &hmd->recenter_transform.orientation);

			struct xrt_vec3 rotated_first_position;
			math_quat_rotate_vec3(&hmd->recenter_transform.orientation, &relation->pose.position,
			                      &rotated_first_position);
			float eye_height_m = debug_get_float_option_psvr2_recenter_eye_height_m();
			if (!isfinite(eye_height_m) || eye_height_m < 0.5f || eye_height_m > 2.5f) {
				eye_height_m = 1.6f;
			}
			hmd->recenter_transform.position = (struct xrt_vec3){
			    -rotated_first_position.x,
			    eye_height_m - rotated_first_position.y,
			    -rotated_first_position.z,
			};
			hmd->recenter_initialized = true;
			PSVR2_WARN(
			    hmd, "PSVR2_RECENTER_ON_FIRST_POSE: centred first HMD pose at (0, %.2f, 0) with forward -Z",
			    eye_height_m);
		}
	}
	transform = hmd->recenter_transform;
	bool initialized = hmd->recenter_initialized;
#ifdef XRT_OS_OSX
	psvr2_publish_tracking_locked(hmd);
#endif
	os_mutex_unlock(&hmd->data_lock);

	if (!initialized) {
		return;
	}

	math_pose_transform(&transform, &relation->pose, &relation->pose);

	struct xrt_vec3 transformed_linear_velocity;
	struct xrt_vec3 transformed_angular_velocity;
	math_quat_rotate_vec3(&transform.orientation, &relation->linear_velocity, &transformed_linear_velocity);
	math_quat_rotate_vec3(&transform.orientation, &relation->angular_velocity, &transformed_angular_velocity);
	relation->linear_velocity = transformed_linear_velocity;
	relation->angular_velocity = transformed_angular_velocity;
}

static xrt_result_t
psvr2_hmd_get_tracked_pose(struct xrt_device *xdev,
                           enum xrt_input_name name,
                           int64_t at_timestamp_ns,
                           struct xrt_space_relation *out_relation)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);

	timepoint_ns trace_host_query_ns = os_monotonic_get_ns();
	if (name == XRT_INPUT_GENERIC_EYE_GAZE_POSE && hmd->replay_head && hmd->replay_head->supported.eye_gaze) {
		return xrt_device_get_tracked_pose(hmd->replay_head, name, at_timestamp_ns, out_relation);
	}

	switch (name) {
	case XRT_INPUT_GENERIC_HEAD_POSE: break;
	case XRT_INPUT_GENERIC_EYE_GAZE_POSE:
		if (!hmd->gaze_streams_enabled) {
			return XRT_ERROR_POSE_NOT_SUPPORTED;
		}
		break;
	case XRT_INPUT_GENERIC_STAGE_SPACE_POSE:
		if (!hmd->stage_space_enabled) {
			return XRT_ERROR_POSE_NOT_SUPPORTED;
		}
		*out_relation = (struct xrt_space_relation){
		    .pose = XRT_POSE_IDENTITY,
		    .relation_flags = (enum xrt_space_relation_flags)(
		        XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_POSITION_VALID_BIT |
		        XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT),
		};
		return XRT_SUCCESS;
	default: PSVR2_ERROR(hmd, "unknown input name"); return XRT_ERROR_POSE_NOT_SUPPORTED;
	}

	if (hmd->replay_head != NULL) {
		// Replay mode: recorded head pose, no gaze (an unworn headset's eye tracker would add noise).
		if (name == XRT_INPUT_GENERIC_EYE_GAZE_POSE) {
			*out_relation = (struct xrt_space_relation)XRT_SPACE_RELATION_ZERO;
			return XRT_SUCCESS;
		}
		return xrt_device_get_tracked_pose(hmd->replay_head, XRT_INPUT_GENERIC_HEAD_POSE, at_timestamp_ns,
		                                   out_relation);
	}

	os_mutex_lock(&hmd->data_lock);

	if (hmd->timestamp_samples < TIMESTAMP_SAMPLES) {
		os_mutex_unlock(&hmd->data_lock);
		*out_relation = (struct xrt_space_relation)XRT_SPACE_RELATION_ZERO;
		return XRT_SUCCESS;
	}

	timepoint_ns prediction_ns_hw = at_timestamp_ns - hmd->hw2mono_vts;

#if defined(XRT_OS_OSX) && defined(XRT_FEATURE_MACOS_TIMING_DIAGNOSTICS)
	timepoint_ns trace_latest_slam_vts_ns = hmd->last_slam_vts_ns;
	timepoint_ns trace_latest_imu_vts_ns = hmd->last_imu_vts_ns;
	time_duration_ns trace_hw2mono_vts = hmd->hw2mono_vts;
#endif

	struct xrt_relation_chain chain = {0};

	// Push the eye pose before the head pose if required, so that we're returning the gaze relative to the head
	if (name == XRT_INPUT_GENERIC_EYE_GAZE_POSE) {
		if (hmd->et_data.gaze_relation_history == NULL) {
			os_mutex_unlock(&hmd->data_lock);
			*out_relation = (struct xrt_space_relation)XRT_SPACE_RELATION_ZERO;
			return XRT_SUCCESS;
		}
#ifdef XRT_OS_OSX
		struct xrt_space_relation newest_gaze = XRT_SPACE_RELATION_ZERO;
		int64_t newest_gaze_ns = 0;
		const int64_t stale_after_ns = 150 * U_TIME_1MS_IN_NS;
		if (!m_relation_history_get_latest(hmd->et_data.gaze_relation_history, &newest_gaze_ns, &newest_gaze) ||
		    prediction_ns_hw - newest_gaze_ns > stale_after_ns) {
			os_mutex_unlock(&hmd->data_lock);
			*out_relation = (struct xrt_space_relation)XRT_SPACE_RELATION_ZERO;
			return XRT_SUCCESS;
		}
#endif
		m_relation_history_get(hmd->et_data.gaze_relation_history, prediction_ns_hw,
		                       m_relation_chain_reserve(&chain));
	}

	// Push the SLAM->head offset
	m_relation_chain_push_pose(&chain, &hmd->T_imu_head);

	// Push the normal head pose
	struct xrt_space_relation *tracker_relation = m_relation_chain_reserve(&chain);
	hmd_get_raw_tracker_pose(hmd, prediction_ns_hw, trace_host_query_ns, tracker_relation);
#if defined(XRT_OS_OSX) && defined(XRT_FEATURE_MACOS_TIMING_DIAGNOSTICS)
	if (name == XRT_INPUT_GENERIC_HEAD_POSE) {
		psvr2_timing_trace_enqueue_horizon(hmd, trace_host_query_ns, prediction_ns_hw,
		                                   &tracker_relation->pose.position);
	}
#endif

	os_mutex_unlock(&hmd->data_lock);

	// Resolve the final relation
	m_relation_chain_resolve(&chain, out_relation);
	psvr2_apply_first_pose_recenter(hmd, out_relation);

#if defined(XRT_OS_OSX) && defined(XRT_FEATURE_MACOS_TIMING_DIAGNOSTICS)
	if (name == XRT_INPUT_GENERIC_HEAD_POSE) {
		psvr2_timing_trace_pose(trace_host_query_ns, at_timestamp_ns, prediction_ns_hw,
		                        trace_latest_slam_vts_ns, trace_latest_imu_vts_ns, trace_hw2mono_vts,
		                        out_relation);
	}
#endif

	return XRT_SUCCESS;
}

#define PSVR2_VISIBILITY_OUTLINE_POINTS 96

static xrt_result_t
psvr2_hmd_get_visibility_mask(struct xrt_device *xdev,
                              enum xrt_visibility_mask_type type,
                              uint32_t view_index,
                              struct xrt_visibility_mask **out_mask)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);
	const struct xrt_fov fov = xdev->hmd->distortion.fov[view_index];
	struct xrt_vec2 centre;
	struct xrt_vec2 outline[PSVR2_VISIBILITY_OUTLINE_POINTS];
	const float r2 = debug_get_float_option_psvr2_visibility_mask_r2();
	const float margin = debug_get_float_option_psvr2_visibility_mask_margin();

	if (view_index < 2 && debug_get_bool_option_psvr2_visibility_mask() &&
	    psvr2_visibility_outline(hmd->distortion_calibration, (int)view_index, r2, margin, ARRAY_SIZE(outline),
	                             &centre, outline)) {
		u_visibility_mask_from_outline(type, &fov, &centre, outline, ARRAY_SIZE(outline), out_mask);
		PSVR2_INFO(hmd, "Visibility mask type %d for view %u from the lens (r2 %.2f, margin %.2f)", (int)type,
		           view_index, r2, margin);
	} else {
		u_visibility_mask_get_default(type, &fov, out_mask);
		PSVR2_INFO(hmd, "Visibility mask type %d for view %u: default corners", (int)type, view_index);
	}
	return *out_mask != NULL ? XRT_SUCCESS : XRT_ERROR_ALLOCATION;
}

static xrt_result_t
psvr2_hmd_get_view_poses(struct xrt_device *xdev,
                         const struct xrt_vec3 *default_eye_relation,
                         int64_t at_timestamp_ns,
                         enum xrt_view_type view_type,
                         uint32_t view_count,
                         struct xrt_space_relation *out_head_relation,
                         struct xrt_fov *out_fovs,
                         struct xrt_pose *out_poses)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);

	os_mutex_lock(&hmd->data_lock);
	if (hmd->ipd_updated) {
		hmd->info.lens_horizontal_separation_meters = hmd->ipd_mm / 1000.0;
		PSVR2_DEBUG(hmd, "IPD updated to %u mm", hmd->ipd_mm);
		hmd->ipd_updated = false;
	}
	os_mutex_unlock(&hmd->data_lock);

	struct xrt_vec3 eye_relation = *default_eye_relation;
	eye_relation.x = hmd->info.lens_horizontal_separation_meters;

	return u_device_get_view_poses(xdev, &eye_relation, at_timestamp_ns, view_type, view_count, out_head_relation,
	                               out_fovs, out_poses);
}

void
process_imu_record(struct psvr2_hmd *hmd, size_t index, struct imu_usb_record *in, timepoint_ns estimated_sample_time)
{
	struct imu_record imu_data;

	imu_data.vts_us = __le32_to_cpu(in->vts_us);
	for (int i = 0; i < 3; i++) {
		imu_data.accel[i] = __le16_to_cpu(in->accel[i]);
		imu_data.gyro[i] = __le16_to_cpu(in->gyro[i]);
	}
	imu_data.dp_frame_cnt = __le16_to_cpu(in->dp_frame_cnt);
	imu_data.dp_line_cnt = __le16_to_cpu(in->dp_line_cnt);
	imu_data.imu_ts_us = __le16_to_cpu(in->imu_ts_us);
	imu_data.status = __le16_to_cpu(in->status);

	PSVR2_TRACE(hmd,
	            "Record #%d: TS %u vts %u "
	            "accel { %d, %d, %d } gyro { %d, %d, %d } "
	            "dp_frame_cnt %u dp_line_cnt %u status %u",
	            (int)index, imu_data.imu_ts_us, imu_data.vts_us, imu_data.accel[0], imu_data.accel[1],
	            imu_data.accel[2], imu_data.gyro[0], imu_data.gyro[1], imu_data.gyro[2], imu_data.dp_frame_cnt,
	            imu_data.dp_line_cnt, imu_data.status);

	uint32_t last_imu_vts_us = hmd->last_imu_vts_us;
	uint32_t last_imu_ts = hmd->last_imu_ts;

	hmd->last_imu_vts_us = imu_data.vts_us; /* Last VTS timestamp */
	hmd->last_imu_ts = imu_data.imu_ts_us;

	hmd->last_gyro.x = -DEG_TO_RAD(imu_data.gyro[1] * GYRO_SCALE);
	hmd->last_gyro.y = DEG_TO_RAD(imu_data.gyro[2] * GYRO_SCALE);
	hmd->last_gyro.z = -DEG_TO_RAD(imu_data.gyro[0] * GYRO_SCALE);

	hmd->last_accel.x = -imu_data.accel[1] * ACCEL_SCALE;
	hmd->last_accel.y = imu_data.accel[2] * ACCEL_SCALE;
	hmd->last_accel.z = -imu_data.accel[0] * ACCEL_SCALE;

	// @note Overflow expected and fine, since this is an unsigned subtraction
	uint32_t imu_vts_delta_us = imu_data.vts_us - last_imu_vts_us;
	uint16_t imu_delta_us = imu_data.imu_ts_us - last_imu_ts;

	hmd->last_imu_vts_ns += (timepoint_ns)imu_vts_delta_us * U_TIME_1US_IN_NS;
	hmd->last_imu_ns += (timepoint_ns)imu_delta_us * U_TIME_1US_IN_NS;

#ifdef XRT_OS_OSX
	hmd->tracking_imu_estimated_ns = estimated_sample_time;
#endif
	const timepoint_ns now_vts = hmd->last_imu_vts_ns;
	const timepoint_ns now_imu = hmd->last_imu_ns;

	/*
	 * The headset produces gyro samples at 2 kHz, but vts_us only ticks at
	 * 1 kHz: the two samples in each pair therefore carry the same VTS value.
	 * imu_ts_us does preserve the 500 us separation. Keep last_imu_vts_ns as
	 * the unwrapped raw VTS tick, but reconstruct the actual sample time in
	 * that same VTS domain. Feed the fine timestamp both to clock-offset
	 * estimation and to dead reckoning so the two 2 kHz samples do not look
	 * simultaneous.
	 */
	timepoint_ns sample_vts_ns = now_vts;
	if (imu_vts_delta_us == 0 && imu_delta_us == 500) {
		sample_vts_ns += 500 * U_TIME_1US_IN_NS;
	}

	m_clock_offset_a2b(IMU_FREQ, sample_vts_ns, estimated_sample_time, &hmd->hw2mono_vts);
	m_clock_offset_a2b(IMU_FREQ, now_imu, estimated_sample_time, &hmd->hw2mono_imu);

#if defined(XRT_OS_OSX) && defined(XRT_FEATURE_MACOS_TIMING_DIAGNOSTICS)
	psvr2_timing_trace_imu(hmd, &imu_data, estimated_sample_time, sample_vts_ns, now_imu);
#endif

	if (hmd->timestamp_samples < TIMESTAMP_SAMPLES) {
		hmd->timestamp_samples++;
	}

	m_ff_vec3_f32_push(hmd->ff_gyro, &hmd->last_gyro, sample_vts_ns);
}

static void
process_status_report(struct psvr2_hmd *hmd, uint8_t *buf, int bytes_read, timepoint_ns received_ns)
{
	struct status_record_hdr *hdr = (struct status_record_hdr *)buf;

	hmd->dprx_status = hdr->dprx_status;
	hmd->proximity_sensor = hdr->prox_sensor_flag;
#ifdef XRT_OS_OSX
	if (hdr->function_button && !hmd->function_button) {
		psvr2_function_button_press(&hmd->function_button_gesture, received_ns);
	}
#endif
	hmd->function_button = hdr->function_button;

	hmd->ipd_updated |= (hmd->ipd_mm != hdr->ipd_dial_mm);
	hmd->ipd_mm = hdr->ipd_dial_mm;

	size_t i = 0;
	uint8_t *cur = buf + sizeof(struct status_record_hdr);
	uint8_t *end = buf + bytes_read;
	size_t num_imu_samples = (size_t)(end - cur) / sizeof(struct imu_usb_record);
#ifdef XRT_OS_OSX
	if (num_imu_samples > 0)
		hmd->tracking_imu_received_ns = received_ns;
#endif
	while (cur < end && i < num_imu_samples) {
		struct imu_usb_record imu;
		memcpy(&imu, cur, sizeof(struct imu_usb_record));

		process_imu_record(hmd, i, &imu, received_ns - (num_imu_samples - 1 - i) * IMU_PERIOD_NS);

		cur += sizeof(struct imu_usb_record);
		i++;
	}
}

bool
psvr2_usb_xfer_continue(struct libusb_transfer *xfer, const char *type)
{
	struct psvr2_hmd *hmd = xfer->user_data;

	switch (xfer->status) {
	case LIBUSB_TRANSFER_OVERFLOW:
		PSVR2_ERROR(hmd, "%s xfer returned overflow!", type);
		/* Fall through */
	case LIBUSB_TRANSFER_ERROR:
	case LIBUSB_TRANSFER_TIMED_OUT:
	case LIBUSB_TRANSFER_CANCELLED:
	case LIBUSB_TRANSFER_STALL:
	case LIBUSB_TRANSFER_NO_DEVICE:
		os_thread_helper_lock(&hmd->usb_thread);
		hmd->usb_active_xfers--;
		os_thread_helper_signal_locked(&hmd->usb_thread);
		os_thread_helper_unlock(&hmd->usb_thread);
		PSVR2_TRACE(hmd, "%s xfer is aborting with status %d", type, xfer->status);
		return false;

	case LIBUSB_TRANSFER_COMPLETED: break;
	}

	return true;
}

static void LIBUSB_CALL
status_xfer_cb(struct libusb_transfer *xfer)
{
	DRV_TRACE_MARKER();

	if (!psvr2_usb_xfer_continue(xfer, "Status")) {
		return;
	}

	timepoint_ns received_ns = os_monotonic_get_ns();

	/* handle status packet */
	struct psvr2_hmd *hmd = xfer->user_data;
	os_mutex_lock(&hmd->data_lock);
	if ((size_t)xfer->actual_length >= sizeof(struct status_record_hdr)) {
		PSVR2_TRACE(hmd, "Status - %d bytes", xfer->actual_length);
		PSVR2_TRACE_HEX(hmd, xfer->buffer, xfer->actual_length);

		process_status_report(hmd, xfer->buffer, xfer->actual_length, received_ns);
#ifdef XRT_OS_OSX
		psvr2_publish_tracking_locked(hmd);
#endif
	}
	os_mutex_unlock(&hmd->data_lock);

	libusb_submit_transfer(xfer);
}

bool
psvr2_led_detector_owns_exposure_timing(const struct psvr2_hmd *hmd)
{
	// Outside mode 4 the camera frames (e.g. mode-16 passthrough) are not the exposures the headset's LED
	// detections come from, so they must not drive the Sense LED schedule.
	return hmd->led_detector_blobs && hmd->camera_mode != PSVR2_CAMERA_MODE_4;
}

bool
psvr2_led_detector_blobs_requested(void)
{
	return debug_get_bool_option_psvr2_led_detector_blobs();
}

static int
compare_i32(const void *a, const void *b)
{
	int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
	return (x > y) - (x < y);
}

//! Adds one PSVR2_LATENCY_DIAG sample (arrival minus exposure). Called with data_lock held.
static void
psvr2_latency_diag_add_locked(struct psvr2_hmd *hmd, int kind, timepoint_ns received_ns, int64_t exposure_ns)
{
	if (exposure_ns == 0) {
		return;
	}
	uint32_t *count = &hmd->latency_diag.count[kind];
	if (*count < ARRAY_SIZE(hmd->latency_diag.us[kind])) {
		hmd->latency_diag.us[kind][(*count)++] = (int32_t)((received_ns - exposure_ns) / U_TIME_1US_IN_NS);
	}
}

//! Logs and resets the PSVR2_LATENCY_DIAG window once it is 5 s old. Called with data_lock held.
static void
psvr2_latency_diag_maybe_log_locked(struct psvr2_hmd *hmd, timepoint_ns now_ns)
{
	if (hmd->latency_diag.window_start_ns == 0) {
		hmd->latency_diag.window_start_ns = now_ns;
		return;
	}
	if (now_ns - hmd->latency_diag.window_start_ns < 5 * (int64_t)U_TIME_1S_IN_NS) {
		return;
	}
	char text[4][48];
	for (int k = 0; k < 4; k++) {
		uint32_t n = hmd->latency_diag.count[k];
		int32_t *v = hmd->latency_diag.us[k];
		if (n == 0) {
			snprintf(text[k], sizeof(text[k]), "n=0");
			continue;
		}
		qsort(v, n, sizeof(v[0]), compare_i32);
		snprintf(text[k], sizeof(text[k]), "n=%u p5=%.2f p50=%.2f p95=%.2f", n, v[n * 5 / 100] / 1000.0,
		         v[n / 2] / 1000.0, v[n * 95 / 100] / 1000.0);
	}
	PSVR2_WARN(hmd,
	           "LATENCY_DIAG arrival minus exposure, ms: camera_set4 %s | camera_set5 %s | led_detector %s | "
	           "led_detector device time minus camera VTS %s",
	           text[0], text[1], text[2], text[3]);
	memset(hmd->latency_diag.count, 0, sizeof(hmd->latency_diag.count));
	hmd->latency_diag.window_start_ns = now_ns;
}

void
psvr2_push_mode4_passthrough(struct psvr2_hmd *hmd,
                             uint32_t camera_set,
                             const uint8_t *source,
                             size_t source_size,
                             int64_t timestamp_ns,
                             uint32_t device_us,
                             uint32_t sequence)
{
	if (camera_set != 4 || source == NULL || source_size != 2 * PSVR2_MODE4_PT_SOURCE_SIZE || timestamp_ns <= 0)
		return;
	struct xrt_frame_sink *sinks[2] = {0};
	os_mutex_lock(&hmd->data_lock);
	if (hmd->camera_mode == PSVR2_CAMERA_MODE_4) {
		sinks[0] = hmd->passthrough_sinks[0];
		sinks[1] = hmd->passthrough_sinks[1];
	}
	if (sinks[0] == NULL && sinks[1] == NULL) {
		os_mutex_unlock(&hmd->data_lock);
		return;
	}
	hmd->mode4_passthrough_pushes_in_flight++;
	os_mutex_unlock(&hmd->data_lock);
	// Preserve Sense's camera mode and tracking stream. Compression is done
	// outside data_lock, only when an explicit passthrough consumer is attached.
	for (uint32_t eye = 0; eye < 2; eye++) {
		if (sinks[eye] == NULL)
			continue;
		struct xrt_frame *frame = NULL;
		u_frame_create_one_off(XRT_FORMAT_BC4, 1024, 1016, &frame);
		if (psvr2_mode4_encode_passthrough(source + eye * PSVR2_MODE4_PT_SOURCE_SIZE,
		                                   PSVR2_MODE4_PT_SOURCE_SIZE, frame->data, frame->size)) {
			frame->timestamp = timestamp_ns;
			frame->source_timestamp = (int64_t)device_us * U_TIME_1US_IN_NS;
			frame->source_sequence = sequence;
			frame->source_id = eye;
			xrt_sink_push_frame(sinks[eye], frame);
		}
		xrt_frame_reference(&frame, NULL);
	}
	os_mutex_lock(&hmd->data_lock);
	hmd->mode4_passthrough_pushes_in_flight--;
	os_mutex_unlock(&hmd->data_lock);
}

static void LIBUSB_CALL
img_xfer_cb(struct libusb_transfer *xfer)
{
	DRV_TRACE_MARKER();

	if (!psvr2_usb_xfer_continue(xfer, "Camera frame")) {
		return;
	}

	struct psvr2_hmd *hmd = xfer->user_data;
	timepoint_ns received_ns = os_monotonic_get_ns();
	struct t_timing_event_sink *timing_sinks[2] = {0};
	struct xrt_frame_sink *frame_sinks[2] = {0};
	struct t_timing_event timing_event = {0};
	bool push_timing_event = false;
	uint32_t camera_vts_us = 0;
	uint32_t camera_sequence_id = 0;
	uint16_t camera_set = 0;
	uint16_t camera_width = 0;
	uint16_t camera_height = 0;
	int64_t camera_timestamp_ns = 0;
	if (xfer->actual_length > 0) {
		os_mutex_lock(&hmd->data_lock);
		struct psvr2_camera_diagnostics *diag = &hmd->camera_diagnostics;
		diag->frame_count++;
		diag->last_packet_size = (uint32_t)xfer->actual_length;
		diag->last_interval_ns = diag->last_arrival_ns == 0 ? 0 : received_ns - diag->last_arrival_ns;
		if (diag->first_arrival_ns == 0) {
			diag->first_arrival_ns = received_ns;
		}
		diag->last_arrival_ns = received_ns;
		if (xfer->actual_length >= 2 && xfer->buffer[0] == 'V' && xfer->buffer[1] == 'I') {
			diag->vi_signature_count++;
			if ((size_t)xfer->actual_length >= sizeof(struct camera_usb_header)) {
				struct camera_usb_header header;
				memcpy(&header, xfer->buffer, sizeof(header));
				camera_vts_us = diag->last_vts_us = __le32_to_cpu(header.vts_us);
				camera_sequence_id = diag->last_sequence_id = __le32_to_cpu(header.sequence_id);
				camera_set = diag->last_camera_set = __le16_to_cpu(header.camera_set);
				camera_width = diag->last_image_width = __le16_to_cpu(header.image_width);
				camera_height = diag->last_image_height = __le16_to_cpu(header.image_height);
				if (hmd->timestamp_samples >= TIMESTAMP_SAMPLES) {
					int32_t camera_to_imu_us = (int32_t)(diag->last_vts_us - hmd->last_imu_vts_us);
					diag->last_vts_monotonic_ns = hmd->last_imu_vts_ns + hmd->hw2mono_vts +
					                              (int64_t)camera_to_imu_us * U_TIME_1US_IN_NS;
					camera_timestamp_ns = diag->last_vts_monotonic_ns;
					if (diag->last_vts_us != hmd->last_camera_event_vts_us &&
					    !psvr2_led_detector_owns_exposure_timing(hmd)) {
						uint32_t interval_us =
						    diag->last_vts_us - hmd->last_camera_event_vts_us;
						uint32_t sequence_delta =
						    diag->last_sequence_id - hmd->last_camera_event_sequence;
						bool have_previous_event =
						    hmd->last_camera_event_vts_us != 0 && sequence_delta != 0;
						hmd->last_camera_event_vts_us = diag->last_vts_us;
						hmd->last_camera_event_sequence = diag->last_sequence_id;
						timing_event = (struct t_timing_event){
						    .type = T_TIMING_EVENT_TYPE_CAMERA_EXPOSURE_START,
						    .camera_exposure_start =
						        {
						            .sequence_id = diag->last_sequence_id,
						            .timestamp_ns = diag->last_vts_monotonic_ns,
						            .frame_period_ns = have_previous_event
						                                   ? (uint64_t)interval_us *
						                                         U_TIME_1US_IN_NS /
						                                         sequence_delta
						                                   : 0,
						            .exposure_time_ns = 0,
						        },
						};
						memcpy(timing_sinks, hmd->camera_timing_sinks, sizeof(timing_sinks));
						push_timing_event = true;
					}
				}
				hmd->last_camera_frame_ns = received_ns;
				if (camera_set == 4 && hmd->led_detector_enabled) {
					// Pair this exposure with the detector packet sent for it (which arrives
					// first).
					int32_t best = INT32_MAX;
					for (size_t r = 0; r < ARRAY_SIZE(hmd->led_detector_recent_vts_us); r++) {
						uint32_t ld = hmd->led_detector_recent_vts_us[r];
						int32_t d = (int32_t)(ld - camera_vts_us);
						if (ld != 0 && abs(d) < 4000 && abs(d) < abs(best)) {
							best = d;
						}
					}
					if (best != INT32_MAX) {
						hmd->led_detector_vts_offset_us = best;
						if (hmd->latency_diag.enabled &&
						    hmd->latency_diag.count[3] < ARRAY_SIZE(hmd->latency_diag.us[3])) {
							hmd->latency_diag.us[3][hmd->latency_diag.count[3]++] = best;
						}
					}
				}
				if (hmd->latency_diag.enabled && camera_set >= 4 && camera_set <= 5) {
					psvr2_latency_diag_add_locked(hmd, camera_set - 4, received_ns,
					                              camera_timestamp_ns);
					psvr2_latency_diag_maybe_log_locked(hmd, received_ns);
				}
				if (hmd->camera_mode == PSVR2_CAMERA_MODE_4 && camera_set >= 4 && camera_set <= 5 &&
				    camera_width == 512 && camera_height == 508 && camera_timestamp_ns != 0 &&
				    xfer->actual_length == USB_CAM_HEADER_SIZE + 2 * camera_width * camera_height) {
					size_t first_sink = (camera_set - 4) * 2;
					frame_sinks[0] = hmd->camera_frame_sinks[first_sink];
					frame_sinks[1] = hmd->camera_frame_sinks[first_sink + 1];
					if (frame_sinks[0] != NULL || frame_sinks[1] != NULL) {
						hmd->camera_frame_pushes_in_flight++;
					}
				}
			}
		}
		diag->last_header_size = MIN((uint32_t)xfer->actual_length, (uint32_t)sizeof(diag->last_header));
		memcpy(diag->last_header, xfer->buffer, diag->last_header_size);
		for (size_t i = 0; i < ARRAY_SIZE(diag->packet_sizes); i++) {
			if (diag->packet_sizes[i].size == (uint32_t)xfer->actual_length ||
			    diag->packet_sizes[i].size == 0) {
				diag->packet_sizes[i].size = (uint32_t)xfer->actual_length;
				diag->packet_sizes[i].count++;
				break;
			}
		}
		os_mutex_unlock(&hmd->data_lock);
		if (push_timing_event) {
			for (size_t i = 0; i < ARRAY_SIZE(timing_sinks); i++) {
				if (timing_sinks[i] != NULL) {
					t_timing_event_sink_push_timing_event(timing_sinks[i], &timing_event);
				}
			}
		}
		for (size_t i = 0; i < ARRAY_SIZE(frame_sinks); i++) {
			if (frame_sinks[i] == NULL) {
				continue;
			}
			struct xrt_frame *frame = NULL;
			u_frame_create_one_off(XRT_FORMAT_L8, camera_width, camera_height, &frame);
			memcpy(frame->data, xfer->buffer + USB_CAM_HEADER_SIZE + i * camera_width * camera_height,
			       camera_width * camera_height);
			// Mode 4 stores 508 image pixels in a 512-byte row. The final four bytes are transport padding,
			// usually 0xff but occasionally patterned, and must not be exposed as bright optical blobs.
			for (uint32_t y = 0; y < camera_height; y++) {
				memset(frame->data + y * frame->stride + PSVR2_MODE4_ACTIVE_IMAGE_WIDTH, 0,
				       camera_width - PSVR2_MODE4_ACTIVE_IMAGE_WIDTH);
			}
			frame->timestamp = camera_timestamp_ns;
			frame->source_timestamp = (int64_t)camera_vts_us * U_TIME_1US_IN_NS;
			frame->source_sequence = camera_sequence_id;
			frame->source_id = (camera_set - 4) * 2 + i;
			xrt_sink_push_frame(frame_sinks[i], frame);
			xrt_frame_reference(&frame, NULL);
		}
		if (frame_sinks[0] != NULL || frame_sinks[1] != NULL) {
			os_mutex_lock(&hmd->data_lock);
			hmd->camera_frame_pushes_in_flight--;
			os_mutex_unlock(&hmd->data_lock);
		}

		if (camera_width == 512 && camera_height == 508 && xfer->actual_length >= USB_CAM_HEADER_SIZE) {
			psvr2_push_mode4_passthrough(hmd, camera_set, xfer->buffer + USB_CAM_HEADER_SIZE,
			                             (size_t)xfer->actual_length - USB_CAM_HEADER_SIZE,
			                             camera_timestamp_ns, camera_vts_us, camera_sequence_id);
		}

		PSVR2_TRACE(hmd, "Camera frame - %d bytes", xfer->actual_length);
		PSVR2_TRACE_HEX(hmd, xfer->buffer, MIN(256, xfer->actual_length));

		if (xfer->actual_length == USB_CAM_MODE10_XFER_SIZE &&
		    hmd->camera_mode == PSVR2_CAMERA_MODE_BOTTOM_SBS_BC4) {
			/*
			 * GAV's native macOS player confirmed mode 0x10 as the useful
			 * stock-headset passthrough mode: a 256-byte 'VI' header followed
			 * by two 1024x1016 BC4 grayscale planes. Keep the data compressed
			 * and let GPU consumers sample BC4 directly.
			 */
			const uint32_t width = 1024;
			const uint32_t height = 1016;
			const size_t header_size = 256;
			const size_t plane_size = (size_t)width * height / 2;

			if (xfer->buffer[0] != 'V' || xfer->buffer[1] != 'I') {
				PSVR2_WARN(hmd, "Unexpected passthrough frame signature %02x %02x", xfer->buffer[0],
				           xfer->buffer[1]);
			} else {
				struct xrt_frame_sink *passthrough_sinks[2] = {NULL, NULL};
				os_mutex_lock(&hmd->data_lock);
				passthrough_sinks[0] = hmd->passthrough_sinks[0];
				passthrough_sinks[1] = hmd->passthrough_sinks[1];
				os_mutex_unlock(&hmd->data_lock);

				for (int eye = 0; eye < 2; eye++) {
					struct xrt_frame_sink *sink = passthrough_sinks[eye];
					if (sink == NULL) {
						continue;
					}

					struct xrt_frame *xf = NULL;
					u_frame_create_one_off(XRT_FORMAT_BC4, width, height, &xf);
					memcpy(xf->data, xfer->buffer + header_size + eye * plane_size, plane_size);
					xf->timestamp = os_monotonic_get_ns();
					xf->source_timestamp = xf->timestamp;
#ifdef XRT_OS_OSX
					/* Preserve the header clock mapping for camera reprojection.
					 * A zero source timestamp explicitly marks arrival-only timing. */
					xf->timestamp = received_ns;
					xf->source_timestamp = 0;
					if (camera_timestamp_ns > 0 && camera_timestamp_ns <= received_ns &&
					    received_ns - camera_timestamp_ns < 250 * U_TIME_1MS_IN_NS) {
						xf->timestamp = camera_timestamp_ns;
						xf->source_timestamp = (int64_t)camera_vts_us * U_TIME_1US_IN_NS;
					}
#endif
					xrt_sink_push_frame(sink, xf);
					xrt_frame_reference(&xf, NULL);
				}
			}
		} else if (xfer->actual_length == USB_CAM_MODE10_XFER_SIZE) {
			for (int d = 0; d < 3; d++) {
				if (u_sink_debug_is_active(&hmd->debug_sinks[d])) {
					struct xrt_frame *xf = NULL;

					int w = 254, h = 508, stride = 256, offset, size_pp;
					if (d == 0) {
						offset = d;
						size_pp = 2;
						u_frame_create_one_off(XRT_FORMAT_L8, stride * 2, h, &xf);
					} else if (d == 1 || d == 2) {
						offset = (d == 1) ? 2 : 5;
						size_pp = 3;
						u_frame_create_one_off(XRT_FORMAT_R8G8B8, stride, h, &xf);
					}

					uint8_t *src = xfer->buffer + 256;
					uint8_t *dest = xf->data;
					for (int y = 0; y < h; y++) {
						int x;

						for (x = 0; x < w; x++) {
							for (int i = 0; i < size_pp; i++) {
								*dest++ = src[offset + i];
							}
							src += 8;
						}
						src += 16; /* Skip 16-bytes at the end of each line */
						           /* Skip output padding pixels */
						while (x++ < stride) {
							for (int i = 0; i < size_pp; i++) {
								*dest++ = 0;
							}
						}
					}
					xf->timestamp = os_monotonic_get_ns();
					u_sink_debug_push_frame(&hmd->debug_sinks[d], xf);
					xrt_frame_reference(&xf, NULL);
				}
			}
		} else if (xfer->actual_length == USB_CAM_MODE1_XFER_SIZE) {
			struct xrt_frame_sink *passthrough_sinks[2] = {NULL, NULL};
			os_mutex_lock(&hmd->data_lock);
			passthrough_sinks[0] = hmd->passthrough_sinks[0];
			passthrough_sinks[1] = hmd->passthrough_sinks[1];
			os_mutex_unlock(&hmd->data_lock);

			bool have_consumer = u_sink_debug_is_active(&hmd->debug_sinks[3]) ||
			                     passthrough_sinks[0] != NULL || passthrough_sinks[1] != NULL;
			if (have_consumer) {
				struct xrt_frame *xf = NULL;
				u_frame_create_one_off(XRT_FORMAT_L8, 1280, 640, &xf);

				uint8_t *src = xfer->buffer + 256;
				memcpy(xf->data, src, 640 * 1280);
				xf->timestamp = os_monotonic_get_ns();
				xf->source_timestamp = xf->timestamp;

				if (u_sink_debug_is_active(&hmd->debug_sinks[3])) {
					u_sink_debug_push_frame(&hmd->debug_sinks[3], xf);
				}

				for (int eye = 0; eye < 2; eye++) {
					struct xrt_frame_sink *sink = passthrough_sinks[eye];
					if (sink == NULL) {
						continue;
					}

					struct xrt_rect roi = {
					    .offset = {.w = eye * 640, .h = 0},
					    .extent = {.w = 640, .h = 640},
					};
					struct xrt_frame *eye_frame = NULL;
					u_frame_create_roi(xf, roi, &eye_frame);
					xrt_sink_push_frame(sink, eye_frame);
					xrt_frame_reference(&eye_frame, NULL);
				}

				xrt_frame_reference(&xf, NULL);
			}
		}
	}

	libusb_submit_transfer(xfer);
}

static void
process_slam_record(struct psvr2_hmd *hmd, uint8_t *buf, int bytes_read, timepoint_ns received_ns)
{
	struct slam_usb_record slam;
	assert(bytes_read >= (int)sizeof(struct slam_usb_record));
	memcpy(&slam, buf, sizeof(struct slam_usb_record));

	if (slam.unknown1 != 3) {
		PSVR2_TRACE(hmd, "SLAM - unknown1 field was not 3, it was %d", slam.unknown1);
	}
	// assert(usb_data->unknown1 == 3 || usb_data->unknown1 == 0);

	os_mutex_lock(&hmd->data_lock);

#ifdef XRT_OS_OSX
	hmd->tracking_slam_received_ns = received_ns;
#endif
	const struct xrt_quat old_pose_orientation = hmd->last_slam_pose.orientation;

	uint32_t last_slam_vts_us = hmd->last_slam_vts_us;
	hmd->last_slam_vts_us = __le32_to_cpu(slam.vts_ts_us);
	timepoint_ns vts_ns = hmd->last_slam_vts_ns +=
	    (timepoint_ns)(hmd->last_slam_vts_us - last_slam_vts_us) * U_TIME_1US_IN_NS;

	//@todo: Manual axis correction should come from calibration somewhere I think
	hmd->last_slam_pose.position.x = __lef32_to_cpu(slam.pos[2]);
	hmd->last_slam_pose.position.y = __lef32_to_cpu(slam.pos[1]);
	hmd->last_slam_pose.position.z = -__lef32_to_cpu(slam.pos[0]);
	hmd->last_slam_pose.orientation.w = __lef32_to_cpu(slam.orient[0]);
	hmd->last_slam_pose.orientation.x = -__lef32_to_cpu(slam.orient[2]);
	hmd->last_slam_pose.orientation.y = -__lef32_to_cpu(slam.orient[1]);
	hmd->last_slam_pose.orientation.z = __lef32_to_cpu(slam.orient[3]);

	// Always choose nearest quaternion to last slam pose. This prevents the motion estimation from thinking the
	// device has rotated nearly 360 degrees when the SLAM tracker gives us the 2nd poled quaternion for the
	// orientation, since it does not appear to do any kind of continuity checking itself.
	if (math_quat_dot(&old_pose_orientation, &hmd->last_slam_pose.orientation) < 0.0f) {
		hmd->last_slam_pose.orientation.w = -hmd->last_slam_pose.orientation.w;
		hmd->last_slam_pose.orientation.x = -hmd->last_slam_pose.orientation.x;
		hmd->last_slam_pose.orientation.y = -hmd->last_slam_pose.orientation.y;
		hmd->last_slam_pose.orientation.z = -hmd->last_slam_pose.orientation.z;
	}

	struct xrt_pose tmp = hmd->slam_correction_pose;
	math_quat_normalize(&tmp.orientation);
	math_quat_rotate(&tmp.orientation, &hmd->last_slam_pose.orientation, &hmd->pose.orientation);
	hmd->pose.position = hmd->last_slam_pose.position;
	math_vec3_accum(&tmp.position, &hmd->pose.position);

	PSVR2_TRACE(hmd, "SLAM - %d leftover bytes", (int)sizeof(slam.remainder));
	PSVR2_TRACE_HEX(hmd, slam.remainder, sizeof(slam.remainder));

	struct xrt_pose_sample pose_sample = {
	    .timestamp_ns = vts_ns,
	    .pose = hmd->pose,
	};

	struct xrt_space_relation relation = {
	    .pose = pose_sample.pose,
	    .relation_flags = (enum xrt_space_relation_flags)(
	        XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_POSITION_VALID_BIT |
	        XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT),
	};

#if defined(XRT_OS_OSX) && defined(XRT_FEATURE_MACOS_TIMING_DIAGNOSTICS)
	// What the previous pose predicted for this one, for the timing traces.
	struct xrt_space_relation prior_relation = XRT_SPACE_RELATION_ZERO;
	timepoint_ns prior_relation_ts = 0;
	bool have_prior_relation =
	    m_relation_history_get_latest(hmd->slam_relation_history, &prior_relation_ts, &prior_relation);
	struct xrt_vec3 predicted_position = relation.pose.position;
	time_duration_ns prediction_dt_ns = 0;
	if (have_prior_relation && pose_sample.timestamp_ns > prior_relation_ts) {
		prediction_dt_ns = pose_sample.timestamp_ns - prior_relation_ts;
		float dt_s = (float)((double)prediction_dt_ns / 1000000000.0);
		predicted_position.x = prior_relation.pose.position.x + prior_relation.linear_velocity.x * dt_s;
		predicted_position.y = prior_relation.pose.position.y + prior_relation.linear_velocity.y * dt_s;
		predicted_position.z = prior_relation.pose.position.z + prior_relation.linear_velocity.z * dt_s;
	}

	if (have_prior_relation) {
		psvr2_timing_trace_score_horizon(prior_relation_ts, &prior_relation.pose.position,
		                                 pose_sample.timestamp_ns, &relation.pose.position);
	}
#endif

	m_relation_history_push_with_motion_estimation(hmd->slam_relation_history, &relation, pose_sample.timestamp_ns);

	struct xrt_space_relation estimated_relation = relation;
	timepoint_ns estimated_relation_ts = 0;
	if (!m_relation_history_get_latest(hmd->slam_relation_history, &estimated_relation_ts, &estimated_relation)) {
		estimated_relation = relation;
	}
	psvr2_linear_update(&hmd->linear_prediction, &hmd->linear_prediction_params, estimated_relation_ts,
	                    estimated_relation.pose.position, estimated_relation.linear_velocity,
	                    (estimated_relation.relation_flags & XRT_SPACE_RELATION_POSITION_VALID_BIT) != 0 &&
	                        (estimated_relation.relation_flags & XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT) !=
	                            0);
	psvr2_continuity_update(&hmd->continuity_prediction, &hmd->continuity_params, &hmd->linear_prediction,
	                        &hmd->linear_prediction_params, received_ns);
	float alpha = debug_get_float_option_psvr2_linear_velocity_alpha();
	if (alpha < 0.0f)
		alpha = 0.0f;
	if (alpha > 1.0f)
		alpha = 1.0f;
	if (!hmd->filtered_linear_velocity_initialized) {
		hmd->filtered_linear_velocity = estimated_relation.linear_velocity;
		hmd->filtered_linear_velocity_initialized = true;
	} else {
		hmd->filtered_linear_velocity.x +=
		    alpha * (estimated_relation.linear_velocity.x - hmd->filtered_linear_velocity.x);
		hmd->filtered_linear_velocity.y +=
		    alpha * (estimated_relation.linear_velocity.y - hmd->filtered_linear_velocity.y);
		hmd->filtered_linear_velocity.z +=
		    alpha * (estimated_relation.linear_velocity.z - hmd->filtered_linear_velocity.z);
	}

#if defined(XRT_OS_OSX) && defined(XRT_FEATURE_MACOS_TIMING_DIAGNOSTICS)
	psvr2_timing_trace_slam(hmd, received_ns, vts_ns, &estimated_relation);
	if (have_prior_relation) {
		psvr2_timing_trace_prediction(hmd, vts_ns, prediction_dt_ns, &relation.pose.position,
		                              &predicted_position, &prior_relation.linear_velocity,
		                              &estimated_relation.linear_velocity);
	}
#endif

#ifdef XRT_OS_OSX
	psvr2_publish_tracking_locked(hmd);
#endif
	os_mutex_unlock(&hmd->data_lock);
}

static void LIBUSB_CALL
slam_xfer_cb(struct libusb_transfer *xfer)
{
	DRV_TRACE_MARKER();

	if (!psvr2_usb_xfer_continue(xfer, "SLAM frame")) {
		return;
	}

	struct psvr2_hmd *hmd = xfer->user_data;
	timepoint_ns received_ns = os_monotonic_get_ns();
	if (xfer->actual_length == sizeof(struct slam_usb_record)) {
		process_slam_record(hmd, xfer->buffer, xfer->actual_length, received_ns);
	}

	libusb_submit_transfer(xfer);
}

/*
 * PSVR2_LED_DETECTOR_RECORD format (little-endian): "PSLD" then a u32 version (1); per packet a u64 host
 * monotonic receipt time in ns, the u32 transfer length and the u32 stored length, then the stored bytes. A
 * full-size packet is stored compactly: its 64-byte header, then per section the u32 record count and only that
 * many 36-byte records (unused slots are always zero). Other lengths are stored raw.
 */
#define PSVR2_LD_HEADER_SIZE 64
#define PSVR2_LD_SECTIONS 4
#define PSVR2_LD_RECORD_SIZE 36
#define PSVR2_LD_SECTION_RECORDS 256

static void
psvr2_led_detector_record_packet(struct psvr2_hmd *hmd, const uint8_t *data, uint32_t length)
{
	FILE *file = hmd->led_detector_record;
	const uint64_t now_ns = (uint64_t)os_monotonic_get_ns();
	const uint32_t section_size = 4 + PSVR2_LD_SECTION_RECORDS * PSVR2_LD_RECORD_SIZE;
	uint8_t compact[USB_LD_XFER_SIZE];
	const uint8_t *stored = data;
	uint32_t stored_length = length;

	if (length == PSVR2_LD_HEADER_SIZE + PSVR2_LD_SECTIONS * section_size && length <= sizeof(compact)) {
		memcpy(compact, data, PSVR2_LD_HEADER_SIZE);
		stored_length = PSVR2_LD_HEADER_SIZE;
		for (uint32_t s = 0; s < PSVR2_LD_SECTIONS; s++) {
			const uint8_t *section = data + PSVR2_LD_HEADER_SIZE + s * section_size;
			uint32_t count = (uint32_t)section[0] | (uint32_t)section[1] << 8 | (uint32_t)section[2] << 16 |
			                 (uint32_t)section[3] << 24;
			uint32_t kept = count < PSVR2_LD_SECTION_RECORDS ? count : PSVR2_LD_SECTION_RECORDS;
			memcpy(compact + stored_length, section, 4 + kept * PSVR2_LD_RECORD_SIZE);
			stored_length += 4 + kept * PSVR2_LD_RECORD_SIZE;
		}
		stored = compact;
	}

	uint8_t prefix[16];
	for (int i = 0; i < 8; i++) {
		prefix[i] = (uint8_t)(now_ns >> (8 * i));
	}
	for (int i = 0; i < 4; i++) {
		prefix[8 + i] = (uint8_t)(length >> (8 * i));
		prefix[12 + i] = (uint8_t)(stored_length >> (8 * i));
	}
	if (fwrite(prefix, sizeof(prefix), 1, file) != 1 || fwrite(stored, stored_length, 1, file) != 1) {
		PSVR2_ERROR(hmd, "PSVR2_LED_DETECTOR_RECORD: write failed, recording stopped");
		fclose(file);
		hmd->led_detector_record = NULL;
		return;
	}
	hmd->led_detector_packets++;
}

static uint32_t
read_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

//! A no-op blob source for detector observations: the joint tracker does not call back into it.
static void
led_detector_blobwatch_mark(struct t_blobwatch *tbw,
                            const struct t_blob_observation *tbo,
                            t_constellation_device_id_t device_id)
{
	(void)tbw;
	(void)tbo;
	(void)device_id;
}

static struct t_blobwatch led_detector_blobwatch = {
    .mark_blob_device = led_detector_blobwatch_mark,
    .destroy = NULL,
};

/*!
 * One detector packet: timing (PSVR2_LATENCY_DIAG, exposure events while no camera frames arrive) and, with
 * PSVR2_LED_DETECTOR_BLOBS, one blob observation per camera.
 *
 * The packet is a 64-byte header (device time in µs at offset 8, frame counter at 20) and four camera sections,
 * each a u32 count and up to 256 36-byte records. A record holds a bounding box (u16 xmin, xmax, ymin, ymax at 4)
 * and u32 intensity moments m00, m10, m01 at 12, the first moments measured from xmin and ymin, in mode-4 image
 * pixels (layout and coordinates established against Monado's own blobs, see
 * doc/macos-pssense-6dof-integration.md).
 */
static void
psvr2_led_detector_process(struct psvr2_hmd *hmd, const uint8_t *data, uint32_t length)
{
	const timepoint_ns received_ns = os_monotonic_get_ns();
	const uint32_t device_us = read_le32(data + 8);
	const uint32_t counter = read_le32(data + 20);
	const uint32_t section_size = 4 + PSVR2_LD_SECTION_RECORDS * PSVR2_LD_RECORD_SIZE;

	struct t_blob_sink *sinks[4] = {0};
	struct t_timing_event_sink *timing_sinks[2] = {0};
	struct t_timing_event timing_event = {0};
	bool push_timing_event = false;
	int64_t exposure_ns = 0;

	os_mutex_lock(&hmd->data_lock);
	hmd->led_detector_recent_vts_us[hmd->led_detector_recent_next++ % ARRAY_SIZE(hmd->led_detector_recent_vts_us)] =
	    device_us;
	if (hmd->timestamp_samples >= TIMESTAMP_SAMPLES) {
		// The exposure's camera VTS, mapped to host time as a camera frame's is.
		uint32_t vts_us = device_us - (uint32_t)hmd->led_detector_vts_offset_us;
		int32_t to_imu_us = (int32_t)(vts_us - hmd->last_imu_vts_us);
		exposure_ns = hmd->last_imu_vts_ns + hmd->hw2mono_vts + (int64_t)to_imu_us * U_TIME_1US_IN_NS;
		if (hmd->latency_diag.enabled) {
			psvr2_latency_diag_add_locked(hmd, 2, received_ns, exposure_ns);
			psvr2_latency_diag_maybe_log_locked(hmd, received_ns);
		}
		// The Sense LED schedule follows exposures. Announce them from here when no camera frames arrive, or
		// when the camera mode's frames are not the detector's exposures.
		bool cameras_flowing = hmd->last_camera_frame_ns != 0 &&
		                       received_ns - hmd->last_camera_frame_ns < 200 * (int64_t)U_TIME_1MS_IN_NS;
		if (hmd->led_detector_blobs && (!cameras_flowing || psvr2_led_detector_owns_exposure_timing(hmd))) {
			uint32_t interval_us = device_us - hmd->last_led_detector_event_vts_us;
			uint32_t frames = counter - hmd->last_led_detector_event_counter;
			bool have_previous = hmd->last_led_detector_event_vts_us != 0 && frames != 0 && frames < 8;
			timing_event = (struct t_timing_event){
			    .type = T_TIMING_EVENT_TYPE_CAMERA_EXPOSURE_START,
			    .camera_exposure_start =
			        {
			            .sequence_id = counter,
			            .timestamp_ns = exposure_ns,
			            .frame_period_ns =
			                have_previous ? (uint64_t)interval_us * U_TIME_1US_IN_NS / frames : 0,
			            .exposure_time_ns = 0,
			        },
			};
			memcpy(timing_sinks, hmd->camera_timing_sinks, sizeof(timing_sinks));
			push_timing_event = true;
		}
		hmd->last_led_detector_event_vts_us = device_us;
		hmd->last_led_detector_event_counter = counter;
	}
	bool push_blobs = exposure_ns != 0 && length == PSVR2_LD_HEADER_SIZE + PSVR2_LD_SECTIONS * section_size;
	if (push_blobs) {
		memcpy(sinks, hmd->led_detector_blob_sinks, sizeof(sinks));
		push_blobs = sinks[0] != NULL || sinks[1] != NULL || sinks[2] != NULL || sinks[3] != NULL;
		if (push_blobs) {
			hmd->led_detector_pushes_in_flight++;
		}
	}
	os_mutex_unlock(&hmd->data_lock);

	if (push_timing_event) {
		for (size_t i = 0; i < ARRAY_SIZE(timing_sinks); i++) {
			if (timing_sinks[i] != NULL) {
				t_timing_event_sink_push_timing_event(timing_sinks[i], &timing_event);
			}
		}
	}
	if (!push_blobs) {
		return;
	}

	// Only the USB event thread runs this, one packet at a time; the sinks copy the blobs.
	static struct t_blob blobs[XRT_CONSTELLATION_MAX_BLOBS_PER_FRAME];
	for (uint32_t s = 0; s < PSVR2_LD_SECTIONS && s < 4; s++) {
		if (sinks[s] == NULL) {
			continue;
		}
		const uint8_t *section = data + PSVR2_LD_HEADER_SIZE + s * section_size;
		uint32_t count = read_le32(section);
		if (count > PSVR2_LD_SECTION_RECORDS) {
			count = PSVR2_LD_SECTION_RECORDS;
		}
		uint32_t n = 0;
		for (uint32_t r = 0; r < count && n < XRT_CONSTELLATION_MAX_BLOBS_PER_FRAME; r++) {
			const uint8_t *rec = section + 4 + r * PSVR2_LD_RECORD_SIZE;
			uint16_t xmin = (uint16_t)(rec[4] | rec[5] << 8), xmax = (uint16_t)(rec[6] | rec[7] << 8);
			uint16_t ymin = (uint16_t)(rec[8] | rec[9] << 8), ymax = (uint16_t)(rec[10] | rec[11] << 8);
			uint32_t m00 = read_le32(rec + 12);
			if (m00 == 0 || xmax < xmin || ymax < ymin) {
				continue;
			}
			struct t_blob *b = &blobs[n];
			*b = (struct t_blob){0};
			b->blob_id = n;
			b->matched_device_id = XRT_CONSTELLATION_INVALID_DEVICE_ID;
			b->matched_device_led_id = XRT_CONSTELLATION_INVALID_LED_ID;
			b->center.x = (float)xmin + (float)((double)read_le32(rec + 16) / m00);
			b->center.y = (float)ymin + (float)((double)read_le32(rec + 20) / m00);
			b->bounding_box.offset.w = xmin;
			b->bounding_box.offset.h = ymin;
			b->bounding_box.extent.w = xmax - xmin + 1;
			b->bounding_box.extent.h = ymax - ymin + 1;
			b->size.x = (float)(xmax - xmin + 1);
			b->size.y = (float)(ymax - ymin + 1);
			// The records carry no peak value.
			b->brightness = 1.0f;
			n++;
		}
		struct t_blob_observation observation = {
		    .source = &led_detector_blobwatch,
		    .id = counter,
		    .timestamp_ns = exposure_ns,
		    .blobs = blobs,
		    .num_blobs = n,
		};
		t_blob_sink_push_blobs(sinks[s], &observation);
	}

	os_mutex_lock(&hmd->data_lock);
	hmd->led_detector_pushes_in_flight--;
	os_mutex_unlock(&hmd->data_lock);
}

static void LIBUSB_CALL
led_detector_xfer_cb(struct libusb_transfer *xfer)
{
	DRV_TRACE_MARKER();
	struct psvr2_hmd *hmd = xfer->user_data;

	if (!psvr2_usb_xfer_continue(xfer, "LED Detector")) {
		return;
	}
	if (hmd->led_detector_record != NULL && xfer->actual_length > 0) {
		psvr2_led_detector_record_packet(hmd, xfer->buffer, (uint32_t)xfer->actual_length);
	}
	if (xfer->actual_length >= PSVR2_LD_HEADER_SIZE) {
		psvr2_led_detector_process(hmd, xfer->buffer, (uint32_t)xfer->actual_length);
	}
	PSVR2_TRACE(hmd, "LED Detector xfer size %u", xfer->actual_length);

	libusb_submit_transfer(xfer);
}

static void LIBUSB_CALL
dump_xfer_cb(struct libusb_transfer *xfer)
{
	DRV_TRACE_MARKER();
	struct psvr2_hmd *hmd = xfer->user_data;
	const char *name = NULL;

	if (xfer == hmd->led_detector_xfer)
		name = "LED Detector";
	else if (xfer == hmd->relocalizer_xfer)
		name = "RP";
	else if (xfer == hmd->vd_xfer)
		name = "VD";
	assert(name != NULL);

	if (!psvr2_usb_xfer_continue(xfer, name)) {
		return;
	}

	PSVR2_TRACE(hmd, "%s xfer size %u", name, xfer->actual_length);
	PSVR2_TRACE_HEX(hmd, xfer->buffer, xfer->actual_length);

	libusb_submit_transfer(xfer);
}

static void *
psvr2_usb_thread(void *ptr)
{
	U_TRACE_SET_THREAD_NAME("PSVR2: USB communication");
	os_thread_name_self("PSVR2: USB");
	os_thread_set_qos_user_interactive_self();

	struct psvr2_hmd *hmd = ptr;

	os_thread_helper_lock(&hmd->usb_thread);
	while (os_thread_helper_is_running_locked(&hmd->usb_thread) && !hmd->usb_complete) {
		os_thread_helper_unlock(&hmd->usb_thread);

		libusb_handle_events_completed(hmd->ctx, &hmd->usb_complete);

		os_thread_helper_lock(&hmd->usb_thread);
	}

	os_thread_helper_unlock(&hmd->usb_thread);

	// Shut down USB communication
	psvr2_usb_stop(hmd);

	/*
	 * Cancelling a libusb transfer is asynchronous: every submitted transfer
	 * must reach its callback before the transfer can be freed. In particular,
	 * one event-handling pass is not sufficient on macOS and can leave Darwin
	 * callbacks referring to freed transfers during libusb_exit().
	 */
	int attempts = 0;
	os_thread_helper_lock(&hmd->usb_thread);
	while (hmd->usb_active_xfers > 0 && attempts < 10) {
		os_thread_helper_unlock(&hmd->usb_thread);
		int ret = libusb_handle_events_timeout_completed(
		    hmd->ctx, &(struct timeval){.tv_sec = 0, .tv_usec = 100000}, NULL);
		if (ret < 0 && ret != LIBUSB_ERROR_INTERRUPTED) {
			PSVR2_WARN(hmd, "libusb_handle_events failed while stopping: %d", ret);
			os_thread_helper_lock(&hmd->usb_thread);
			break;
		}
		attempts++;
		os_thread_helper_lock(&hmd->usb_thread);
	}
	hmd->usb_transfers_drained = hmd->usb_active_xfers == 0;
	if (!hmd->usb_transfers_drained) {
		PSVR2_WARN(hmd, "Leaving libusb resources allocated because %d transfers did not finish cancellation",
		           hmd->usb_active_xfers);
	}
	os_thread_helper_unlock(&hmd->usb_thread);

	return NULL;
}

struct psvr2_interface_info
{
	int interface_no;
	int altmode;
	const char *name;
	bool auxiliary;
};

static const struct psvr2_interface_info interface_list[] = {
    {.interface_no = PSVR2_STATUS_INTERFACE, .altmode = 1, .name = "status", .auxiliary = false},
    {.interface_no = PSVR2_SLAM_INTERFACE, .altmode = 0, .name = "SLAM", .auxiliary = false},
    {.interface_no = PSVR2_GAZE_INTERFACE, .altmode = 0, .name = "Gaze", .auxiliary = true},
    {.interface_no = PSVR2_CAMERA_INTERFACE, .altmode = 0, .name = "Camera", .auxiliary = true},
    {.interface_no = PSVR2_LD_INTERFACE, .altmode = 0, .name = "LED Detector", .auxiliary = true},
    {.interface_no = PSVR2_RP_INTERFACE, .altmode = 0, .name = "Relocalizer", .auxiliary = true},
    {.interface_no = PSVR2_VD_INTERFACE, .altmode = 0, .name = "VD", .auxiliary = true},
};

static bool
psvr2_usb_open(struct psvr2_hmd *hmd, struct xrt_prober_device *xpdev)
{
	int res;

	res = libusb_init(&hmd->ctx);
	if (res < 0) {
		PSVR2_ERROR(hmd, "Failed to init USB");
		return false;
	}

	hmd->dev = libusb_open_device_with_vid_pid(hmd->ctx, xpdev->vendor_id, xpdev->product_id);
	if (hmd->dev == NULL) {
		PSVR2_ERROR(hmd, "Failed to open USB device");
		return false;
	}

	for (size_t i = 0; i < sizeof(interface_list) / sizeof(interface_list[0]); i++) {
		int intf_no = interface_list[i].interface_no;
		int altmode = interface_list[i].altmode;
		const char *name = interface_list[i].name;

		if (intf_no == PSVR2_CAMERA_INTERFACE && !hmd->camera_streams_enabled) {
			continue;
		}
		if (intf_no == PSVR2_GAZE_INTERFACE && !hmd->gaze_streams_enabled) {
			continue;
		}
		if (intf_no == PSVR2_LD_INTERFACE && !hmd->led_detector_enabled) {
			continue;
		}
		if (interface_list[i].auxiliary && intf_no != PSVR2_CAMERA_INTERFACE &&
		    intf_no != PSVR2_GAZE_INTERFACE && intf_no != PSVR2_LD_INTERFACE &&
		    !hmd->auxiliary_streams_enabled) {
			continue;
		}

		res = libusb_claim_interface(hmd->dev, intf_no);
		if (res < 0) {
			PSVR2_ERROR(hmd, "Failed to claim USB %s interface", name);
			return false;
		}
		res = libusb_set_interface_alt_setting(hmd->dev, intf_no, altmode);
		if (res < 0) {
			PSVR2_ERROR(hmd, "Failed to set USB %s interface alt %d", name, altmode);
			return false;
		}
	}

	return true;
}

bool
get_psvr2_control(struct psvr2_hmd *hmd, uint16_t report_id, uint8_t subcmd, uint8_t *out_data, uint32_t buf_size)
{
	struct sie_ctrl_pkt pkt = {0};
	int ret;

	assert(buf_size <= sizeof(pkt.data));

	pkt.report_id = __cpu_to_le16(report_id);
	pkt.subcmd = __cpu_to_le16(subcmd);
	pkt.len = __cpu_to_le32(buf_size);

	ret = libusb_control_transfer(hmd->dev, LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_ENDPOINT | 0x80, 0x1,
	                              report_id, 0x0, (unsigned char *)&pkt, buf_size + 8, 100);
	if (ret < 0) {
		PSVR2_ERROR(hmd, "Failed to get report id %u subcmd %u, reason %d", report_id, subcmd, ret);
		return false;
	}

	memcpy(out_data, pkt.data, buf_size);

	return true;
}

bool
send_psvr2_control(struct psvr2_hmd *hmd, uint16_t report_id, uint8_t subcmd, uint8_t *pkt_data, uint32_t pkt_len)
{
	struct sie_ctrl_pkt pkt;
	int ret;

	assert(pkt_len <= sizeof(pkt.data));

	pkt.report_id = __cpu_to_le16(report_id);
	pkt.subcmd = __cpu_to_le16(subcmd);
	pkt.len = __cpu_to_le32(pkt_len);
	memcpy(pkt.data, pkt_data, pkt_len);

	ret = libusb_control_transfer(hmd->dev, LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_ENDPOINT, 0x9, report_id,
	                              0x0, (unsigned char *)&pkt, pkt_len + 8, 100);
	if (ret < 0) {
		PSVR2_ERROR(hmd, "Failed to send report id %u subcmd %u", report_id, subcmd);
		return false;
	}

	return true;
}

bool
set_camera_mode(struct psvr2_hmd *hmd, enum psvr2_camera_mode mode)
{
	struct camera_cmd
	{
		__le32 data[2];
	} cmd;

	cmd.data[0] = __cpu_to_le32(0x1);
	cmd.data[1] = __cpu_to_le32(mode);

	PSVR2_DEBUG(hmd, "Setting camera mode to 0x%x", mode);

	return send_psvr2_control(hmd, PSVR2_REPORT_ID_SET_CAMERA_MODE, 0x1, (uint8_t *)(&cmd), sizeof(cmd));
}

static void
toggle_camera_enable(struct psvr2_hmd *hmd)
{
	hmd->camera_enable = !hmd->camera_enable;

	struct u_var_button *btn = &hmd->camera_enable_btn;
	snprintf(btn->label, sizeof(btn->label),
	         hmd->camera_enable ? "Disable camera streams" : "Enable camera streams");

	if (hmd->camera_enable) {
		set_camera_mode(hmd, hmd->camera_mode);
	} else {
		set_camera_mode(hmd, PSVR2_CAMERA_MODE_OFF);
	}
}

bool
set_brightness(struct psvr2_hmd *hmd, float brightness)
{
	uint8_t brightness_byte = CLAMP(brightness * 31, 0, 31);

	return send_psvr2_control(hmd, PSVR2_REPORT_ID_SET_BRIGHTNESS, 1, &brightness_byte, sizeof(brightness_byte));
}

bool
get_firmware_info(struct psvr2_hmd *hmd, struct pkt_firmware_info *out_firmware_info)
{
	if (!get_psvr2_control(hmd, 0x81, 0x1, (uint8_t *)out_firmware_info, sizeof(*out_firmware_info))) {
		PSVR2_ERROR(hmd, "Failed to get device firmware info packet.");
		return false;
	}

	return true;
}

static xrt_result_t
psvr2_get_brightness(struct xrt_device *xdev, float *brightness)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);

	os_mutex_lock(&hmd->data_lock);
	*brightness = hmd->brightness;
	os_mutex_unlock(&hmd->data_lock);

	return XRT_SUCCESS;
}

static xrt_result_t
psvr2_set_brightness(struct xrt_device *xdev, float brightness, bool relative)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);

	// Handle relative brightness adjustment
	brightness = relative ? hmd->brightness + brightness : brightness;

	if (!set_brightness(hmd, brightness)) {
		PSVR2_ERROR(hmd, "Failed to set brightness to %.2f", brightness);
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}

	os_mutex_lock(&hmd->data_lock);
	hmd->brightness = brightness;
	os_mutex_unlock(&hmd->data_lock);

	return XRT_SUCCESS;
}

static xrt_result_t
psvr2_hmd_set_output(struct xrt_device *xdev, enum xrt_output_name name, const struct xrt_output_value *value)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);

	switch (name) {
	case XRT_OUTPUT_NAME_PSVR2_HAPTIC: {
		if (!debug_get_bool_option_psvr2_headset_haptics()) {
			return XRT_ERROR_OUTPUT_UNSUPPORTED;
		}

		const struct xrt_output_value_vibration vibration = value->vibration;

		/*
		 * Sony's headset motor command is a single byte in Hz. PSVR2Toolkit
		 * documents 10-25 Hz (0 stops the motor); values 1-9 are accepted but
		 * effectively become 10 Hz. OpenXR amplitude has no independent
		 * hardware field here, so use it to choose a sensible runtime-selected
		 * frequency when XR_FREQUENCY_UNSPECIFIED (0) is requested.
		 */
		uint8_t rumble_hz = 0;
		if (vibration.amplitude > 0.0f) {
			float requested_hz = vibration.frequency;
			if (!isfinite(requested_hz) || requested_hz <= 0.0f) {
				float amplitude = CLAMP(vibration.amplitude, 0.0f, 1.0f);
				requested_hz = 10.0f + 15.0f * amplitude;
			}
			rumble_hz = (uint8_t)CLAMP((int)lroundf(requested_hz), 10, 25);
		}

		if (!send_psvr2_control(hmd, PSVR2_REPORT_ID_SET_PERIPHERAL, PSVR2_SET_PERIPHERAL_SUBCMD_MOTOR,
		                        &rumble_hz, sizeof(rumble_hz))) {
			PSVR2_ERROR(hmd, "Failed to set headset rumble to %u Hz", rumble_hz);
			return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
		}
		break;
	}
	default: return XRT_ERROR_OUTPUT_UNSUPPORTED;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
psvr2_hmd_get_compositor_info(struct xrt_device *xdev,
                              const struct xrt_device_compositor_mode *mode,
                              struct xrt_device_compositor_info *out_info)
{
	// @note The scanout duration is the same for both 90hz and 120hz VR modes
	const double scanout_duration = 2040.0 / 2200.0;

	*out_info = (struct xrt_device_compositor_info){
	    .panel_refresh_type = XRT_PANEL_REFRESH_TYPE_ROLLING,
	    .scanout_direction = XRT_SCANOUT_DIRECTION_TOP_TO_BOTTOM,
	    .scanout_time_ns = mode->frame_interval_ns * scanout_duration,
	};

	return XRT_SUCCESS;
}

static void
cycle_camera_mode(struct psvr2_hmd *hmd)
{
	struct u_var_button *btn = &hmd->camera_mode_btn;

	switch (hmd->camera_mode) {
	default:
		hmd->camera_mode++;
		snprintf(btn->label, sizeof(btn->label), "Camera Mode 0x%x", hmd->camera_mode);
		break;
	case PSVR2_CAMERA_MODE_BOTTOM_SBS_BC4:
		hmd->camera_mode = PSVR2_CAMERA_MODE_BOTTOM_SBS_CROPPED;
		snprintf(btn->label, sizeof(btn->label), "Camera Mode 0x1");
		break;
	}

	if (hmd->camera_enable) {
		set_camera_mode(hmd, hmd->camera_mode);
	} else {
		set_camera_mode(hmd, PSVR2_CAMERA_MODE_OFF);
	}
}


static bool
psvr2_usb_start(struct psvr2_hmd *hmd)
{
	bool result = false;
	int res;

	os_thread_helper_lock(&hmd->usb_thread);

	/* Status endpoint */
	hmd->status_xfer = libusb_alloc_transfer(0);
	if (hmd->status_xfer == NULL) {
		PSVR2_ERROR(hmd, "Could not alloc USB transfer for status reports");
		goto out;
	}
	uint8_t *status_buf = malloc(USB_STATUS_XFER_SIZE);
	libusb_fill_interrupt_transfer(hmd->status_xfer, hmd->dev, LIBUSB_ENDPOINT_IN | PSVR2_STATUS_ENDPOINT,
	                               status_buf, USB_STATUS_XFER_SIZE, status_xfer_cb, hmd, 0);
	hmd->status_xfer->flags |= LIBUSB_TRANSFER_FREE_BUFFER;

	res = libusb_submit_transfer(hmd->status_xfer);
	if (res < 0) {
		PSVR2_ERROR(hmd, "Could not submit USB transfer for status reports");
		goto out;
	}
	hmd->usb_active_xfers++;
	hmd->usb_transfers_drained = false;

	/* Camera data is not needed for HMD tracking. */
	hmd->camera_enable = hmd->camera_streams_enabled;
	hmd->camera_mode = hmd->auxiliary_streams_enabled ? PSVR2_CAMERA_MODE_10 : PSVR2_CAMERA_MODE_BOTTOM_SBS_BC4;
	long requested_camera_mode = debug_get_num_option_psvr2_camera_mode();
	if (requested_camera_mode >= PSVR2_CAMERA_MODE_BOTTOM_SBS_CROPPED &&
	    requested_camera_mode <= PSVR2_CAMERA_MODE_BOTTOM_SBS_BC4) {
		hmd->camera_mode = (enum psvr2_camera_mode)requested_camera_mode;
	}
	hmd->camera_diagnostics.configured_mode = (uint8_t)hmd->camera_mode;
	if (hmd->camera_streams_enabled) {
		set_camera_mode(hmd, hmd->camera_mode);

		for (int i = 0; i < NUM_CAM_XFERS; i++) {
			hmd->camera_xfers[i] = libusb_alloc_transfer(0);
			if (hmd->camera_xfers[i] == NULL) {
				PSVR2_ERROR(hmd, "Could not alloc USB transfer %d for camera data", i);
				goto out;
			}

			uint8_t *recv_buf = malloc(USB_CAM_MAX_XFER_SIZE);

			libusb_fill_bulk_transfer(hmd->camera_xfers[i], hmd->dev,
			                          LIBUSB_ENDPOINT_IN | PSVR2_CAMERA_ENDPOINT, recv_buf,
			                          USB_CAM_MAX_XFER_SIZE, img_xfer_cb, hmd, 0);
			hmd->camera_xfers[i]->flags |= LIBUSB_TRANSFER_FREE_BUFFER;

			res = libusb_submit_transfer(hmd->camera_xfers[i]);
			if (res < 0) {
				PSVR2_ERROR(hmd, "Could not submit USB transfer %d for camera data", i);
				goto out;
			}
			hmd->usb_active_xfers++;
		}
	}

	/* SLAM endpoint */
	hmd->slam_xfer = libusb_alloc_transfer(0);
	if (hmd->slam_xfer == NULL) {
		PSVR2_ERROR(hmd, "Could not alloc USB transfer for SLAM data");
		goto out;
	}
	uint8_t *slam_buf = malloc(USB_SLAM_XFER_SIZE);
	libusb_fill_bulk_transfer(hmd->slam_xfer, hmd->dev, LIBUSB_ENDPOINT_IN | PSVR2_SLAM_ENDPOINT, slam_buf,
	                          USB_SLAM_XFER_SIZE, slam_xfer_cb, hmd, 0);
	hmd->slam_xfer->flags |= LIBUSB_TRANSFER_FREE_BUFFER;

	res = libusb_submit_transfer(hmd->slam_xfer);
	if (res < 0) {
		PSVR2_ERROR(hmd, "Could not submit USB transfer for SLAM data");
		goto out;
	}
	hmd->usb_active_xfers++;

	if (hmd->led_detector_enabled) {
		/* LD endpoint */
		hmd->led_detector_xfer = libusb_alloc_transfer(0);
		if (hmd->led_detector_xfer == NULL) {
			PSVR2_ERROR(hmd, "Could not alloc USB transfer for LED Detector data");
			goto out;
		}
		uint8_t *led_detector_buf = malloc(USB_LD_XFER_SIZE);
		libusb_fill_bulk_transfer(hmd->led_detector_xfer, hmd->dev, LIBUSB_ENDPOINT_IN | PSVR2_LD_ENDPOINT,
		                          led_detector_buf, USB_LD_XFER_SIZE, led_detector_xfer_cb, hmd, 0);
		hmd->led_detector_xfer->flags |= LIBUSB_TRANSFER_FREE_BUFFER;

		res = libusb_submit_transfer(hmd->led_detector_xfer);
		if (res < 0) {
			PSVR2_ERROR(hmd, "Could not submit USB transfer for LED Detector data");
			goto out;
		}
		hmd->usb_active_xfers++;
	}

	if (hmd->auxiliary_streams_enabled) {
		/* RP endpoint */
		hmd->relocalizer_xfer = libusb_alloc_transfer(0);
		if (hmd->relocalizer_xfer == NULL) {
			PSVR2_ERROR(hmd, "Could not alloc USB transfer for RP data");
			goto out;
		}
		uint8_t *relocalizer_buf = malloc(USB_RP_XFER_SIZE);
		libusb_fill_bulk_transfer(hmd->relocalizer_xfer, hmd->dev, LIBUSB_ENDPOINT_IN | PSVR2_RP_ENDPOINT,
		                          relocalizer_buf, USB_RP_XFER_SIZE, dump_xfer_cb, hmd, 0);
		hmd->relocalizer_xfer->flags |= LIBUSB_TRANSFER_FREE_BUFFER;

		res = libusb_submit_transfer(hmd->relocalizer_xfer);
		if (res < 0) {
			PSVR2_ERROR(hmd, "Could not submit USB transfer for RP data");
			goto out;
		}
		hmd->usb_active_xfers++;

		/* VD endpoint */
		hmd->vd_xfer = libusb_alloc_transfer(0);
		if (hmd->vd_xfer == NULL) {
			PSVR2_ERROR(hmd, "Could not alloc USB transfer for VD data");
			goto out;
		}
		uint8_t *vd_buf = malloc(USB_VD_XFER_SIZE);
		libusb_fill_bulk_transfer(hmd->vd_xfer, hmd->dev, LIBUSB_ENDPOINT_IN | PSVR2_VD_ENDPOINT, vd_buf,
		                          USB_VD_XFER_SIZE, dump_xfer_cb, hmd, 0);
		hmd->vd_xfer->flags |= LIBUSB_TRANSFER_FREE_BUFFER;

		res = libusb_submit_transfer(hmd->vd_xfer);
		if (res < 0) {
			PSVR2_ERROR(hmd, "Could not submit USB transfer for VD data");
			goto out;
		}
		hmd->usb_active_xfers++;
	}

	/*
	 * Gaze interface is claimed above when available, but do not start the
	 * gaze transfer/control thread here. Eye/face feature reference counting
	 * activates it lazily in psvr2_begin_feature.
	 */
	result = true;

out:
	os_thread_helper_unlock(&hmd->usb_thread);
	return result;
}

static void
set_slam_correction(struct psvr2_hmd *hmd)
{
	os_mutex_lock(&hmd->data_lock);
	math_pose_invert(&hmd->last_slam_pose, &hmd->slam_correction_pose);
	os_mutex_unlock(&hmd->data_lock);
}

static void
reset_slam_correction(struct psvr2_hmd *hmd)
{
	os_mutex_lock(&hmd->data_lock);
	hmd->slam_correction_pose = (struct xrt_pose)SLAM_POSE_CORRECTION;
	os_mutex_unlock(&hmd->data_lock);
}

static void
update_brightness(struct psvr2_hmd *hmd)
{
	(void)set_brightness(hmd, hmd->brightness);
}

#define TRANSFERS_LIST(_, hmd)                                                                                         \
	for (int i = 0; i < NUM_CAM_XFERS; i++) {                                                                      \
		_(hmd->camera_xfers[i])                                                                                \
	}                                                                                                              \
	_(hmd->status_xfer)                                                                                            \
	_(hmd->slam_xfer)                                                                                              \
	_(hmd->led_detector_xfer)                                                                                      \
	_(hmd->relocalizer_xfer)                                                                                       \
	_(hmd->vd_xfer)                                                                                                \
	_(hmd->gaze_xfer)

static void
psvr2_usb_stop(struct psvr2_hmd *hmd)
{
#define X(xfer)                                                                                                        \
	if (xfer) {                                                                                                    \
		int ret = libusb_cancel_transfer(xfer);                                                                \
		/* Already-completed transfers report NOT_FOUND. */                                                    \
		if (ret != 0 && ret != LIBUSB_ERROR_NOT_FOUND) {                                                       \
			PSVR2_ERROR(hmd, "failed to cancel transfer: %s", libusb_error_name(ret));                     \
		}                                                                                                      \
	}

	// Called exclusively from psvr2_usb_thread after libusb_handle_events_completed exits.
	TRANSFERS_LIST(X, hmd);

#undef X
}

void
psvr2_usb_destroy(struct psvr2_hmd *hmd)
{
#define X(xfer)                                                                                                        \
	if (xfer) {                                                                                                    \
		libusb_free_transfer(xfer);                                                                            \
		xfer = NULL;                                                                                           \
	}

	TRANSFERS_LIST(X, hmd);

#undef X
}

struct distortion_calibration_block
{
	uint8_t version_unk;
	uint8_t unk[7];
	float distortion_params[32];
};

static void
psvr2_setup_distortion_and_fovs(struct psvr2_hmd *hmd)
{
	/* Each eye has an X offset, a Y offset, and two scale
	 * factors (the main scale factor, and another that
	 * allows for tilting the view, set to 0 for no tilt).
	 * It seems to be stored like this:
	 * struct calibration_t {
	 *	float offsetx_left;
	 *	float offsety_left;
	 *	float offsetx_right;
	 *	float offsety_right;
	 *	float scale1_left;
	 *	float scale2_left;
	 *	float scale1_right;
	 *	float scale2_right;
	 * } calibration;
	 * */
	struct distortion_calibration_block calibration_block;

	uint8_t buf[0x100];
	get_psvr2_control(hmd, 0x8f, 1, buf, sizeof buf);
	memcpy(&calibration_block, buf, sizeof calibration_block);

	memset(hmd->distortion_calibration, 0, sizeof(hmd->distortion_calibration));
	if (calibration_block.version_unk < 4) {
		hmd->distortion_calibration[0] = -0.09919293;
		hmd->distortion_calibration[2] = 0.09919293;
	} else {
		float *p = calibration_block.distortion_params;

		hmd->distortion_calibration[0] = (((-p[0] - p[6]) * 29.9 + 14.95) / 1000.0 - 3.22) / 32.46199;
		hmd->distortion_calibration[1] = (((-p[1] * 29.9) + 14.95) / 1000.0) / 32.46199;

		hmd->distortion_calibration[2] = (((p[6] - p[2]) * 29.9 + 14.95) / 1000.0 + 3.22) / 32.46199;
		hmd->distortion_calibration[3] = (((-p[3] * 29.9) + 14.95) / 1000.0) / 32.46199;

		float left = -p[4] * M_PI / 180.0;
		hmd->distortion_calibration[4] = cosf(left);
		hmd->distortion_calibration[5] = sinf(left);

		float right = -p[5] * M_PI / 180.0;
		hmd->distortion_calibration[6] = cosf(right);
		hmd->distortion_calibration[7] = sinf(right);
	}

	// For tools that draw this headset's lens geometry (scripts/psvr2_lens_rings.py in macos-wine-xr).
	const float *c = hmd->distortion_calibration;
	PSVR2_INFO(hmd, "Lens calibration version %u: %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g",
	           (unsigned)calibration_block.version_unk, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);

	struct xrt_fov *fovs = hmd->base.hmd->distortion.fov;
	fovs[0].angle_up = 53.0f * (M_PI / 180.0f);
	fovs[0].angle_down = -53.0f * (M_PI / 180.0f);
	fovs[0].angle_left = -61.5f * (M_PI / 180.0f);
	fovs[0].angle_right = 43.5f * (M_PI / 180.0f);

	fovs[1].angle_up = fovs[0].angle_up;
	fovs[1].angle_down = fovs[0].angle_down;
	fovs[1].angle_left = -fovs[0].angle_right;
	fovs[1].angle_right = -fovs[0].angle_left;
}

static xrt_result_t
psvr2_begin_feature(struct xrt_device *xdev, enum xrt_device_feature_type type)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);
	if (hmd->replay_head && type == XRT_DEVICE_FEATURE_EYE_TRACKING && hmd->replay_head->supported.eye_gaze) {
		return XRT_SUCCESS;
	}

	switch (type) {
	case XRT_DEVICE_FEATURE_EYE_TRACKING: hmd->eye_feature_enabled = true; break;
	case XRT_DEVICE_FEATURE_FACE_TRACKING: hmd->face_feature_enabled = true; break;
	default: return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}

	if (!hmd->gaze_streams_enabled) {
		if (type == XRT_DEVICE_FEATURE_EYE_TRACKING) {
			hmd->eye_feature_enabled = false;
		} else {
			hmd->face_feature_enabled = false;
		}
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}

	/*
	 * Claiming the gaze interface at device startup is only capability
	 * provisioning. Start the transfer, calibration and control thread on the
	 * first actual feature user so no eye-tracking data is requested merely
	 * because a page/application exists.
	 */
	hmd->et_data.want_enabled = true;
	if (!hmd->et_data.data_mutex_created) {
		os_thread_helper_lock(&hmd->usb_thread);
		int ret = psvr2_start_gaze_tracking(hmd);
		os_thread_helper_unlock(&hmd->usb_thread);
		if (ret < 0) {
			if (type == XRT_DEVICE_FEATURE_EYE_TRACKING) {
				hmd->eye_feature_enabled = false;
			} else {
				hmd->face_feature_enabled = false;
			}
			hmd->et_data.want_enabled = hmd->eye_feature_enabled || hmd->face_feature_enabled;
			return XRT_ERROR_FEATURE_NOT_SUPPORTED;
		}
	}

	return XRT_SUCCESS;
}

static xrt_result_t
psvr2_end_feature(struct xrt_device *xdev, enum xrt_device_feature_type type)
{
	struct psvr2_hmd *hmd = psvr2_hmd(xdev);
	if (hmd->replay_head && type == XRT_DEVICE_FEATURE_EYE_TRACKING && hmd->replay_head->supported.eye_gaze) {
		return XRT_SUCCESS;
	}

	switch (type) {
	case XRT_DEVICE_FEATURE_EYE_TRACKING: hmd->eye_feature_enabled = false; break;
	case XRT_DEVICE_FEATURE_FACE_TRACKING: hmd->face_feature_enabled = false; break;
	default: return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}

	if (!hmd->eye_feature_enabled && !hmd->face_feature_enabled) {
		hmd->et_data.want_enabled = false;
	}

	return XRT_SUCCESS;
}

static struct xrt_binding_input_pair vive_pro_inputs_psvr2[] = {
    {XRT_INPUT_VIVE_PRO_SYSTEM_CLICK, XRT_INPUT_PSVR2_SYSTEM_CLICK},
};

static struct xrt_binding_input_pair blubur_s1_inputs_psvr2[] = {
    {XRT_INPUT_BLUBUR_S1_MENU_CLICK, XRT_INPUT_PSVR2_SYSTEM_CLICK},
};

static struct xrt_binding_input_pair eye_gaze_inputs_psvr2[] = {
    {XRT_INPUT_GENERIC_EYE_GAZE_POSE, XRT_INPUT_GENERIC_EYE_GAZE_POSE},
};

static struct xrt_binding_profile psvr2_binding_profiles[] = {
    {
        .name = XRT_DEVICE_EYE_GAZE_INTERACTION,
        .inputs = eye_gaze_inputs_psvr2,
        .input_count = ARRAY_SIZE(eye_gaze_inputs_psvr2),
    },
    {
        .name = XRT_DEVICE_VIVE_PRO,
        .inputs = vive_pro_inputs_psvr2,
        .input_count = ARRAY_SIZE(vive_pro_inputs_psvr2),
    },
    {
        .name = XRT_DEVICE_BLUBUR_S1,
        .inputs = blubur_s1_inputs_psvr2,
        .input_count = ARRAY_SIZE(blubur_s1_inputs_psvr2),
    },
};

struct xrt_device *
psvr2_hmd_create(struct xrt_prober_device *xpdev)
{
	DRV_TRACE_MARKER();

	// This indicates you won't be using Monado's built-in tracking algorithms.
	enum u_device_alloc_flags flags =
	    (enum u_device_alloc_flags)(U_DEVICE_ALLOC_HMD | U_DEVICE_ALLOC_TRACKING_NONE);

	struct psvr2_hmd *hmd = U_DEVICE_ALLOCATE(struct psvr2_hmd, flags, PSVR2_HMD_INPUT_COUNT, 1);
	hmd->usb_transfers_drained = true;
	hmd->log_level = debug_get_log_option_psvr2_log();
	hmd->auxiliary_streams_enabled = debug_get_bool_option_psvr2_auxiliary_streams();
	hmd->led_detector_enabled = hmd->auxiliary_streams_enabled;
	hmd->latency_diag.enabled = debug_get_bool_option_psvr2_latency_diag();
	// The latency diagnostic compares the LED detector stream with the camera frames, so it opens the stream too.
	hmd->led_detector_blobs = debug_get_bool_option_psvr2_led_detector_blobs();
	hmd->led_detector_vts_offset_us = (int32_t)debug_get_num_option_psvr2_led_detector_vts_offset_us();
	hmd->led_detector_enabled = hmd->led_detector_enabled || hmd->latency_diag.enabled || hmd->led_detector_blobs;
	const char *led_detector_path = debug_get_option_psvr2_led_detector_record();
	if (led_detector_path != NULL && led_detector_path[0] != '\0') {
		/*
		 * Opt-in: record the headset's LED detector stream (interface 8) without the other auxiliary streams,
		 * so camera mode 4 and the conservative macOS USB set are otherwise unchanged.
		 */
		FILE *file = fopen(led_detector_path, "wb");
		static const uint8_t magic[8] = {'P', 'S', 'L', 'D', 1, 0, 0, 0};
		if (file != NULL && fwrite(magic, sizeof(magic), 1, file) == 1) {
			hmd->led_detector_record = file;
			hmd->led_detector_enabled = true;
			PSVR2_INFO(hmd, "Recording the LED detector stream to '%s'", led_detector_path);
		} else {
			PSVR2_ERROR(hmd, "PSVR2_LED_DETECTOR_RECORD: cannot write '%s'", led_detector_path);
			if (file != NULL) {
				fclose(file);
			}
		}
	}
	hmd->camera_streams_enabled = hmd->auxiliary_streams_enabled || debug_get_bool_option_psvr2_camera_streams();
	hmd->gaze_streams_enabled = hmd->auxiliary_streams_enabled || debug_get_bool_option_psvr2_gaze_streams();
	hmd->stage_space_enabled = debug_get_bool_option_psvr2_stage_space();
	if (hmd->stage_space_enabled && !hmd->recenter_on_first_pose) {
		PSVR2_WARN(hmd,
		           "PSVR2_STAGE_SPACE enabled without PSVR2_RECENTER_ON_FIRST_POSE: "
		           "stage Y=0 is the raw SLAM origin, not a calibrated physical floor");
	}
	hmd->camera_diagnostics.enabled = hmd->camera_streams_enabled;
	hmd->camera_diagnostics.configured_mode = (uint8_t)hmd->camera_mode;
	hmd->camera_timing_source.add_sink = psvr2_timing_source_add_sink;
	hmd->camera_timing_source.remove_sink = psvr2_timing_source_remove_sink;

#if defined(XRT_OS_OSX) && defined(XRT_FEATURE_MACOS_TIMING_DIAGNOSTICS)
	psvr2_timing_trace_open();
#endif

	u_tracking_origin_init(hmd->base.tracking_origin, XRT_TRACKING_TYPE_EXTERNAL_SLAM, "PS VR2 Tracking");

	if (os_mutex_init(&hmd->data_lock) != 0) {
		PSVR2_ERROR(hmd, "Failed to init data mutex!");
		goto cleanup;
	}
	hmd->data_lock_initialized = true;

	if (os_thread_helper_init(&hmd->usb_thread) != 0) {
		PSVR2_ERROR(hmd, "Failed to initialise threading");
		goto cleanup;
	}

	m_relation_history_create(&hmd->slam_relation_history);

	if (!psvr2_usb_open(hmd, xpdev)) {
		goto cleanup;
	}

	// This list should be ordered, most preferred first.
	size_t idx = 0;
	hmd->base.hmd->blend_modes[idx++] = XRT_BLEND_MODE_OPAQUE;
	hmd->base.hmd->blend_mode_count = idx;

	u_device_populate_function_pointers(&hmd->base, psvr2_hmd_get_tracked_pose, psvr2_hmd_destroy);

	hmd->base.update_inputs = psvr2_hmd_update_inputs;
	hmd->base.get_view_poses = psvr2_hmd_get_view_poses;
	hmd->base.get_visibility_mask = psvr2_hmd_get_visibility_mask;
	hmd->base.get_brightness = psvr2_get_brightness;
	hmd->base.set_brightness = psvr2_set_brightness;
	hmd->base.set_output = psvr2_hmd_set_output;
	hmd->base.get_compositor_info = psvr2_hmd_get_compositor_info;
	hmd->base.set_passthrough_sinks = psvr2_set_passthrough_sinks;
	hmd->base.set_passthrough_active = psvr2_set_passthrough_active;
#ifdef XRT_OS_OSX
	hmd->base.get_system_passthrough_toggle_count = psvr2_get_system_passthrough_toggle_count;
#endif
	if (hmd->gaze_streams_enabled) {
		hmd->base.begin_feature = psvr2_begin_feature;
		hmd->base.end_feature = psvr2_end_feature;
		hmd->base.get_face_tracking = psvr2_get_face_tracking;
	}

	hmd->pose = (struct xrt_pose)XRT_POSE_IDENTITY;
	hmd->T_imu_head = (struct xrt_pose){
	    .position = {.x = 0.000247f, .y = -0.000273f, .z = 0.104826f},
	    .orientation = XRT_QUAT_IDENTITY,
	};

	m_ff_vec3_f32_alloc(&hmd->ff_gyro, 1024);

	// Print name.
	snprintf(hmd->base.str, XRT_DEVICE_NAME_LEN, "PS VR2 HMD");
	snprintf(hmd->base.serial, XRT_DEVICE_NAME_LEN, "PS VR2 HMD S/N");

	// Setup input.
	hmd->base.name = XRT_DEVICE_PSVR2;
	hmd->base.device_type = XRT_DEVICE_TYPE_HMD;
	hmd->base.inputs[PSVR2_HMD_INPUT_HEAD_POSE].name = XRT_INPUT_GENERIC_HEAD_POSE;
	hmd->base.inputs[PSVR2_HMD_INPUT_HEAD_DETECT].name = XRT_INPUT_GENERIC_HEAD_DETECT;
	hmd->base.inputs[PSVR2_HMD_INPUT_FUNCTION_BUTTON].name = XRT_INPUT_PSVR2_SYSTEM_CLICK;
	hmd->base.inputs[PSVR2_HMD_INPUT_EYE_GAZE_POSE].name = XRT_INPUT_GENERIC_EYE_GAZE_POSE;
	hmd->base.inputs[PSVR2_HMD_INPUT_FB_FACE_TRACKING2_VISUAL].name = XRT_INPUT_FB_FACE_TRACKING2_VISUAL;
	hmd->base.inputs[PSVR2_HMD_INPUT_HTC_EYE_FACE_TRACKING].name = XRT_INPUT_HTC_EYE_FACE_TRACKING;
	hmd->base.inputs[PSVR2_HMD_INPUT_ANDROID_FACE_TRACKING].name = XRT_INPUT_ANDROID_FACE_TRACKING;

	hmd->base.outputs[0].name = XRT_OUTPUT_NAME_PSVR2_HAPTIC;

	if (hmd->gaze_streams_enabled) {
		hmd->base.binding_profiles = psvr2_binding_profiles;
		hmd->base.binding_profile_count = ARRAY_SIZE(psvr2_binding_profiles);
	} else {
		hmd->base.binding_profiles = &psvr2_binding_profiles[1];
		hmd->base.binding_profile_count = ARRAY_SIZE(psvr2_binding_profiles) - 1;
	}

	hmd->base.supported.orientation_tracking = true;
	hmd->base.supported.position_tracking = true;
	hmd->base.supported.presence = true;
	hmd->base.supported.brightness_control = true;
	hmd->base.supported.compositor_info = true;
	hmd->base.supported.force_feedback = debug_get_bool_option_psvr2_headset_haptics();
	hmd->base.supported.eye_gaze = hmd->gaze_streams_enabled;
	hmd->base.supported.face_tracking = hmd->gaze_streams_enabled;
	hmd->base.supported.stage = hmd->stage_space_enabled;

	// Set up display details
	// refresh rate
	hmd->base.hmd->screens[0].nominal_frame_interval_ns = time_s_to_ns(1.0f / 120.0f);
	hmd->base.compute_distortion = psvr2_compute_distortion;

	struct xrt_hmd_parts *parts = hmd->base.hmd;
	parts->distortion.models = XRT_DISTORTION_MODEL_COMPUTE;
	parts->distortion.preferred = XRT_DISTORTION_MODEL_COMPUTE;

	// This default matches the default lens separation
	hmd->ipd_mm = 65;

	hmd->info.display.w_pixels = 4000;
	hmd->info.display.h_pixels = 2040;
	hmd->info.display.w_meters = 0.13f;
	hmd->info.display.h_meters = 0.07f;
	hmd->continuity_prediction_enabled = debug_get_bool_option_psvr2_continuity_prediction();
	hmd->recenter_on_first_pose = debug_get_bool_option_psvr2_recenter_on_first_pose();
	hmd->recenter_transform = (struct xrt_pose)XRT_POSE_IDENTITY;
	if (hmd->recenter_on_first_pose) {
		PSVR2_WARN(hmd, "PSVR2_RECENTER_ON_FIRST_POSE enabled; waiting for first valid HMD pose");
	}
	// Continuity transitions the bounded-acceleration candidate, including raw fallback.
	hmd->acceleration_prediction_enabled =
	    debug_get_bool_option_psvr2_acceleration_prediction() || hmd->continuity_prediction_enabled;
	hmd->continuity_params = (struct psvr2_continuity_params){
	    .tau_s = 0.001f *
	             psvr2_prediction_parameter(debug_get_float_option_psvr2_continuity_tau_ms(), 4.0f, 0.5f, 20.0f),
	    .limit_m = 0.001f * psvr2_prediction_parameter(debug_get_float_option_psvr2_continuity_limit_mm(), 7.5f,
	                                                   0.0f, 20.0f),
	};
	hmd->linear_prediction_params = (struct psvr2_linear_prediction_params){
	    .alpha = psvr2_prediction_parameter(debug_get_float_option_psvr2_acceleration_alpha(), 0.25f, 0.0f, 1.0f),
	    .gain = psvr2_prediction_parameter(debug_get_float_option_psvr2_acceleration_gain(), 0.5f, 0.0f, 1.0f),
	    .max_acceleration =
	        psvr2_prediction_parameter(debug_get_float_option_psvr2_acceleration_limit(), 2.0f, 0.0f, 20.0f),
	    .min_speed =
	        psvr2_prediction_parameter(debug_get_float_option_psvr2_acceleration_min_speed(), 0.01f, 0.0f, 1.0f),
	    .max_horizon_s = 0.001f * psvr2_prediction_parameter(debug_get_float_option_psvr2_acceleration_horizon_ms(),
	                                                         90.0f, 0.0f, 120.0f),
	};
	hmd->info.lens_horizontal_separation_meters = 0.13f / 2.0f;
	hmd->info.lens_vertical_position_meters = 0.07f / 2.0f;
	// These need to be set to avoid an error, but the fovs
	// computed further down are preferred.
	hmd->info.fov[0] = (float)(106.0 * (M_PI / 180.0));
	hmd->info.fov[1] = (float)(106.0 * (M_PI / 180.0));

	if (!u_device_setup_split_side_by_side(&hmd->base, &hmd->info)) {
		PSVR2_ERROR(hmd, "Failed to setup basic device info");
		goto cleanup;
	}

	psvr2_setup_distortion_and_fovs(hmd);

	u_distortion_mesh_fill_in_compute(&hmd->base);

	const struct xrt_pose slam_correction_pose = SLAM_POSE_CORRECTION;
	hmd->slam_correction_pose = slam_correction_pose;

	for (int i = 0; i < 4; i++) {
		u_sink_debug_init(&hmd->debug_sinks[i]);
	}

	u_var_add_root(hmd, "PS VR2 HMD", true);
	u_var_add_pose(hmd, &hmd->pose, "pose");
	u_var_add_pose(hmd, &hmd->slam_correction_pose, "SLAM correction pose");
	{
		hmd->slam_correction_set_btn.cb = (void (*)(void *))set_slam_correction;
		hmd->slam_correction_set_btn.ptr = hmd;
		u_var_add_button(hmd, &hmd->slam_correction_set_btn, "Set");
	}
	{
		hmd->slam_correction_reset_btn.cb = (void (*)(void *))reset_slam_correction;
		hmd->slam_correction_reset_btn.ptr = hmd;
		u_var_add_button(hmd, &hmd->slam_correction_reset_btn, "Reset");
	}

	u_var_add_gui_header(hmd, NULL, "Last IMU data");
	u_var_add_ro_u32(hmd, &hmd->last_imu_vts_us, "VTS Timestamp");
	u_var_add_ro_i64_ns(hmd, &hmd->last_imu_vts_ns, "VTS Timestamp (ns)");
	u_var_add_ro_i64_ns(hmd, &hmd->hw2mono_vts, "hw2mono_vts");
	u_var_add_u16(hmd, &hmd->last_imu_ts, "Timestamp");
	u_var_add_ro_vec3_f32(hmd, &hmd->last_accel, "accel");
	u_var_add_ro_vec3_f32(hmd, &hmd->last_gyro, "gyro");

	u_var_add_gui_header(hmd, NULL, "Last SLAM data");
	u_var_add_ro_u32(hmd, &hmd->last_slam_vts_us, "VTS Timestamp");
	u_var_add_ro_i64_ns(hmd, &hmd->last_slam_vts_ns, "VTS Timestamp (ns)");
	u_var_add_pose(hmd, &hmd->last_slam_pose, "Pose");

	u_var_add_gui_header(hmd, NULL, "Status");
	u_var_add_u8(hmd, &hmd->dprx_status, "HMD Display Port RX status");
	u_var_add_ro_i32(hmd, (int32_t *)&hmd->proximity_sensor, "HMD Proximity");
	u_var_add_bool(hmd, &hmd->function_button, "HMD Function button");
	u_var_add_u8(hmd, &hmd->ipd_mm, "HMD IPD (mm)");

	u_var_add_f32(hmd, &hmd->brightness, "Brightness");
	hmd->brightness_btn.cb = (void (*)(void *))update_brightness;
	hmd->brightness_btn.ptr = hmd;
	u_var_add_button(hmd, &hmd->brightness_btn, "Set Brightness");

	if (hmd->camera_streams_enabled) {
		u_var_add_gui_header(hmd, NULL, "Camera data");
		{
			hmd->camera_enable_btn.cb = (void (*)(void *))toggle_camera_enable;
			hmd->camera_enable_btn.ptr = hmd;
			u_var_add_button(hmd, &hmd->camera_enable_btn, "Disable camera streams");

			hmd->camera_mode_btn.cb = (void (*)(void *))cycle_camera_mode;
			hmd->camera_mode_btn.ptr = hmd;
			u_var_add_button(hmd, &hmd->camera_mode_btn, "Camera Mode 0x10");
		}
		for (int i = 0; i < 3; i++) {
			char name[32];
			sprintf(name, "Substream %d", i);
			u_var_add_sink_debug(hmd, &hmd->debug_sinks[i], name);
		}
		u_var_add_sink_debug(hmd, &hmd->debug_sinks[3], "Mode 1 stream");
	}

	u_var_add_gui_header(hmd, NULL, "Logging");
	u_var_add_log_level(hmd, &hmd->log_level, "log_level");

	float initial_brightness = debug_get_float_option_psvr2_default_brightness();
	if (!set_brightness(hmd, initial_brightness)) {
		PSVR2_WARN(hmd, "Failed to set initial brightness");
	}
	hmd->brightness = initial_brightness;

	struct pkt_firmware_info firmware_info;
	if (get_firmware_info(hmd, &firmware_info)) {
		snprintf(hmd->base.serial, XRT_DEVICE_NAME_LEN, "%.*s", (int)sizeof(firmware_info.pcb_id),
		         firmware_info.pcb_id);

		PSVR2_INFO(hmd, "Headset has firmware version of %08x", __le32_to_cpu(firmware_info.version));
	} else {
		PSVR2_WARN(hmd, "Failed to get device firmware info, serial number will not be correct.");
	}

	// Start USB communications
	hmd->usb_complete = 0;
	if (os_thread_helper_start(&hmd->usb_thread, psvr2_usb_thread, hmd) != 0) {
		PSVR2_ERROR(hmd, "Failed to start USB thread");
		goto cleanup;
	}

	if (!psvr2_usb_start(hmd)) {
		PSVR2_ERROR(hmd, "Failed to submit USB transfers");
		goto cleanup;
	}

	return &hmd->base;

cleanup:
	psvr2_hmd_destroy(&hmd->base);
	return NULL;
}


xrt_result_t
psvr2_set_passthrough_sinks(struct xrt_device *xdev, struct xrt_frame_sink *left, struct xrt_frame_sink *right)
{
	if (xdev == NULL || xdev->name != XRT_DEVICE_PSVR2) {
		return XRT_ERROR_NOT_IMPLEMENTED;
	}

	struct psvr2_hmd *hmd = psvr2_hmd(xdev);
	if (!hmd->camera_streams_enabled) {
		PSVR2_WARN(hmd, "Passthrough requested but camera streaming is disabled; set PSVR2_CAMERA_STREAMS=1");
		return XRT_ERROR_NOT_IMPLEMENTED;
	}

	os_mutex_lock(&hmd->data_lock);
	hmd->passthrough_sinks[0] = NULL;
	hmd->passthrough_sinks[1] = NULL;
	while (hmd->mode4_passthrough_pushes_in_flight > 0) {
		os_mutex_unlock(&hmd->data_lock);
		os_nanosleep(U_TIME_1MS_IN_NS);
		os_mutex_lock(&hmd->data_lock);
	}
	hmd->passthrough_sinks[0] = left;
	hmd->passthrough_sinks[1] = right;
	os_mutex_unlock(&hmd->data_lock);

	return XRT_SUCCESS;
}

xrt_result_t
psvr2_set_passthrough_active(struct xrt_device *xdev, bool active)
{
	if (xdev == NULL || xdev->name != XRT_DEVICE_PSVR2) {
		return XRT_ERROR_NOT_IMPLEMENTED;
	}

	struct psvr2_hmd *hmd = psvr2_hmd(xdev);
	if (!hmd->camera_streams_enabled) {
		return XRT_SUCCESS;
	}

	bool should_toggle = false;
	enum psvr2_camera_mode target_mode = PSVR2_CAMERA_MODE_OFF;
	os_mutex_lock(&hmd->data_lock);
	hmd->passthrough_demand = active;
	if (hmd->camera_mode == PSVR2_CAMERA_MODE_BOTTOM_SBS_BC4 && !hmd->auxiliary_streams_enabled &&
	    hmd->dev != NULL && hmd->camera_enable != active) {
		hmd->camera_enable = active;
		should_toggle = true;
		target_mode = active ? hmd->camera_mode : PSVR2_CAMERA_MODE_OFF;
	}
	os_mutex_unlock(&hmd->data_lock);

	if (should_toggle) {
		PSVR2_INFO(hmd, "%s passthrough camera stream (mode 0x%x)", active ? "Starting" : "Pausing",
		           (unsigned)hmd->camera_mode);
		(void)set_camera_mode(hmd, target_mode);
	}

	return XRT_SUCCESS;
}
