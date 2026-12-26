// Copyright 2025, Beyley Cardellio
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  PSVR2 HMD eye tracking implementation
 *
 * @author Beyley Cardellio <ep1cm1n10n123@gmail.com>
 * @ingroup drv_psvr2
 */

#include "math/m_space.h"
#include "math/m_vec3.h"

#include "util/u_trace_marker.h"
#include "util/u_file.h"
#include "util/u_linux.h"

#include "psvr2.h"

#include <math.h>


// NAN when unset: the persisted user calibration then applies.
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_gaze_yaw_offset_deg, "PSVR2_GAZE_YAW_OFFSET_DEG", NAN)
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_gaze_pitch_offset_deg, "PSVR2_GAZE_PITCH_OFFSET_DEG", NAN)
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_gaze_yaw_gain, "PSVR2_GAZE_YAW_GAIN", NAN)
DEBUG_GET_ONCE_FLOAT_OPTION(psvr2_gaze_pitch_gain, "PSVR2_GAZE_PITCH_GAIN", NAN)

static float
psvr2_gaze_gain(float value)
{
	if (!isfinite(value) || value < 0.5f || value > 1.5f) {
		return 1.0f;
	}
	return value;
}

static float
psvr2_gaze_offset(float value)
{
	if (!isfinite(value) || value < -20.0f || value > 20.0f) {
		return 0.0f;
	}
	return value;
}

static void
psvr2_load_user_gaze_calibration(struct psvr2_hmd *hmd)
{
	float yaw_gain = 1.0f, pitch_gain = 1.0f, yaw_offset = 0.0f, pitch_offset = 0.0f;
	bool loaded = false;
	char path[4096];
	const int length = u_file_get_path_in_config_dir("psvr2/gaze_user_calibration.txt", path, sizeof(path));
	FILE *file = length > 0 && length < (int)sizeof(path) ? fopen(path, "r") : NULL;
	if (file != NULL) {
		char magic[64] = {0};
		const int fields =
		    fscanf(file, "%63s %f %f %f %f", magic, &yaw_gain, &yaw_offset, &pitch_gain, &pitch_offset);
		fclose(file);
		loaded = fields == 5 && strcmp(magic, "PSVR2_GAZE_USER_CALIBRATION_V1") == 0 &&
		         isfinite(yaw_gain) && yaw_gain >= 0.5f && yaw_gain <= 1.5f &&
		         isfinite(pitch_gain) && pitch_gain >= 0.5f && pitch_gain <= 1.5f &&
		         isfinite(yaw_offset) && fabsf(yaw_offset) <= 20.0f &&
		         isfinite(pitch_offset) && fabsf(pitch_offset) <= 20.0f;
		if (!loaded) {
			yaw_gain = pitch_gain = 1.0f;
			yaw_offset = pitch_offset = 0.0f;
		}
	}

	const float override_yaw_gain = debug_get_float_option_psvr2_gaze_yaw_gain();
	const float override_pitch_gain = debug_get_float_option_psvr2_gaze_pitch_gain();
	const float override_yaw_offset = debug_get_float_option_psvr2_gaze_yaw_offset_deg();
	const float override_pitch_offset = debug_get_float_option_psvr2_gaze_pitch_offset_deg();
	yaw_gain = psvr2_gaze_gain(isnan(override_yaw_gain) ? yaw_gain : override_yaw_gain);
	pitch_gain = psvr2_gaze_gain(isnan(override_pitch_gain) ? pitch_gain : override_pitch_gain);
	yaw_offset = psvr2_gaze_offset(isnan(override_yaw_offset) ? yaw_offset : override_yaw_offset);
	pitch_offset = psvr2_gaze_offset(isnan(override_pitch_offset) ? pitch_offset : override_pitch_offset);

	struct psvr2_et_data *et = &hmd->et_data;
	os_mutex_lock(&et->data_mutex);
	const bool changed = et->user_yaw_gain != yaw_gain || et->user_pitch_gain != pitch_gain ||
	                     et->user_yaw_offset_deg != yaw_offset || et->user_pitch_offset_deg != pitch_offset ||
	                     et->user_calibration_loaded != loaded;
	et->user_yaw_gain = yaw_gain;
	et->user_pitch_gain = pitch_gain;
	et->user_yaw_offset_deg = yaw_offset;
	et->user_pitch_offset_deg = pitch_offset;
	et->user_calibration_loaded = loaded;
	os_mutex_unlock(&et->data_mutex);
	if (changed) {
		PSVR2_DEBUG(hmd, "Updated user gaze correction: yaw %.5fx %+0.3f deg, pitch %.5fx %+0.3f deg", yaw_gain,
		            yaw_offset, pitch_gain, pitch_offset);
	}
}


// The GS prefix contains two lens centres before the wearable eye records.
struct psvr2_eye_fit_prefix
{
	uint8_t header[0x24];
	struct __levec3 lens_centre_mm[2];
};

_Static_assert(offsetof(struct pkt_gaze_state, packet_data.left) == 0x5c, "GS left eye offset");
_Static_assert(offsetof(struct pkt_gaze_state, packet_data.right) == 0xa4, "GS right eye offset");

static struct psvr2_eye_fit
decode_eye_fit(const struct pkt_gaze_state *packet)
{
	struct psvr2_eye_fit_prefix prefix;
	memcpy(&prefix, packet, sizeof(prefix));
	const struct xrt_vec3 lens[2] = {__levec3_to_cpu(prefix.lens_centre_mm[0]),
	                                 __levec3_to_cpu(prefix.lens_centre_mm[1])};
	const struct xrt_vec3 separation = m_vec3_sub(lens[1], lens[0]);
	const float spacing = m_vec3_len(separation);
	struct psvr2_eye_fit fit = {0};
	// The dial covers 59–72 mm; allow for a small difference in quantisation.
	if (!isfinite(spacing) || spacing < 57.0f || spacing > 74.0f || fabsf(separation.y) > 3.0f ||
	    fabsf(separation.z) > 3.0f) {
		return fit;
	}
	fit.lens_spacing_mm = spacing;
	const struct pkt_eye_gaze *eyes[] = {&packet->packet_data.left, &packet->packet_data.right};
	for (uint32_t i = 0; i < ARRAY_SIZE(eyes); ++i) {
		const struct pkt_eye_gaze *eye = eyes[i];
		if (eye->gaze_point_mm_valid != 1 || (eye->blink_valid == 1 && eye->blink == 1)) {
			continue;
		}
		// These are the gaze origins in the same head coordinates as the lenses.
		const struct xrt_vec3 origin = __levec3_to_cpu(eye->gaze_point_mm);
		const float x = lens[i].x - origin.x;
		const float y = origin.y - lens[i].y;
		if (isfinite(x) && isfinite(y) && fabsf(x) <= 35.0f && fabsf(y) <= 35.0f) {
			fit.offset_mm[i] = (struct xrt_vec2){x, y};
			fit.valid_eyes |= 1u << i;
		}
	}
	return fit;
}

bool
psvr2_get_eye_fit(struct xrt_device *xdev, struct psvr2_eye_fit *out)
{
	*out = (struct psvr2_eye_fit){0};
	if (xdev == NULL || xdev->name != XRT_DEVICE_PSVR2) {
		return false;
	}
	struct psvr2_et_data *et = &psvr2_hmd(xdev)->et_data;
	if (!et->data_mutex_created) {
		return false;
	}
	os_mutex_lock(&et->data_mutex);
	if (et->eye_fit_updated_ns != 0 && os_monotonic_get_ns() - et->eye_fit_updated_ns <= 200 * U_TIME_1MS_IN_NS) {
		*out = et->eye_fit;
	}
	os_mutex_unlock(&et->data_mutex);
	return true;
}

static void
process_gaze_packet(struct psvr2_hmd *hmd, uint8_t *buf, size_t bytes_read)
{
	struct pkt_gaze_state gaze_state;

	if (bytes_read < sizeof(gaze_state)) {
		PSVR2_WARN(hmd, "Gaze packet too small: %zu bytes", bytes_read);
		return;
	}

	memcpy(&gaze_state, buf, sizeof(gaze_state));

	if (memcmp(gaze_state.header, "GS", 2) != 0) {
		PSVR2_WARN(hmd, "Got gaze with bad header %x%x", gaze_state.header[0], gaze_state.header[1]);
		return;
	}

	hmd->et_data.processed_sample_packet = true;
	hmd->et_data.packet_count++;

	uint32_t remote_sample_timestamp_us = __le32_to_cpu(gaze_state.packet_data.combined.timestamp);

	// wrap-around intentional and A-OK, given these are unsigned
	uint32_t remote_sample_timestamp_delta_us =
	    remote_sample_timestamp_us - hmd->et_data.last_remote_report_sample_time_us;

	hmd->et_data.last_remote_report_sample_time_us = remote_sample_timestamp_us;

	timepoint_ns last_timestamp_ns = hmd->et_data.last_remote_report_sample_time_ns;
	timepoint_ns timestamp_ns = hmd->et_data.last_remote_report_sample_time_ns +
	                            ((int64_t)remote_sample_timestamp_delta_us * U_TIME_1US_IN_NS);
	hmd->et_data.last_remote_report_sample_time_ns = timestamp_ns;

	os_mutex_lock(&hmd->et_data.data_mutex);
	if (remote_sample_timestamp_delta_us != 0) {
		hmd->et_data.eye_fit = decode_eye_fit(&gaze_state);
		hmd->et_data.eye_fit_updated_ns = os_monotonic_get_ns();
	}

	for (int i = 0; i < 2; i++) {
		struct pkt_eye_gaze *eye_gaze_data =
		    i == 0 ? &gaze_state.packet_data.left : &gaze_state.packet_data.right;

		struct xrt_vec3 gaze_point = __levec3_to_cpu(eye_gaze_data->gaze_point_mm);
		math_vec3_scalar_mul(1.0 / 1000.0, &gaze_point); // to meters
		gaze_point.x *= -1;
		gaze_point.z *= -1;

		struct xrt_vec3 gaze_direction = __levec3_to_cpu(eye_gaze_data->gaze_direction);
		// flip to correct coordinate space
		gaze_direction.x *= -1;
		gaze_direction.z *= -1;

		struct psvr2_et_eye_data *eye_data = &hmd->et_data.eyes[i];

		if (eye_gaze_data->blink_valid && eye_data->blink != eye_data->blink_interp) {
			// amount of time needed to blink, this is technically higher what it should be (100ms on the
			// low end for *whole* blink, closed and open, and this value is for reaching one of those
			// extremes), but we want this to feel "smoothed" out for users, since we only get binary blink
			// data from HMD, and apps won't necessarily smooth it out for us, and this number "feels good"
			const timepoint_ns blink_time_ns = U_TIME_1MS_IN_NS * 100LLU;

			// amount of blink movement occurred since last tick
			double blink_delta = (double)(timestamp_ns - last_timestamp_ns) / (double)blink_time_ns;

			// direction interp is moving
			float dir = eye_gaze_data->blink ? 1 : -1;

			eye_data->blink_interp += dir * blink_delta;
			eye_data->blink_interp = CLAMP(eye_data->blink_interp, 0, 1);
		}

		if (eye_gaze_data->gaze_direction_valid) {
			m_filter_euro_vec3_run(&eye_data->gaze_direction_filter, timestamp_ns, &gaze_direction,
			                       &eye_data->filtered_gaze_direction);
			math_vec3_normalize(&eye_data->filtered_gaze_direction);
		}

		eye_data->blink = eye_gaze_data->blink;
		eye_data->blink_valid = eye_gaze_data->blink_valid;
		eye_data->gaze_direction = gaze_direction;
		eye_data->gaze_direction_valid = eye_gaze_data->gaze_direction_valid;
		eye_data->gaze_point = gaze_point;
		eye_data->gaze_point_valid = eye_gaze_data->gaze_point_mm_valid;
		eye_data->pupil_diameter = __lef32_to_cpu(eye_gaze_data->pupil_diameter_mm) / 1000.0; // to m
		eye_data->pupil_diameter_valid = eye_gaze_data->pupil_diameter_valid;
		eye_data->unk_float_2_valid = eye_gaze_data->unk_bool_2;
		eye_data->unk_float_2 = __levec2_to_cpu(eye_gaze_data->unk_float_2);
		eye_data->unk_float_4_valid = eye_gaze_data->unk_bool_3;
		eye_data->unk_float_4 = __levec2_to_cpu(eye_gaze_data->unk_float_4);
	}

	{
		struct pkt_gaze_combined *combined = &gaze_state.packet_data.combined;

		struct xrt_vec3 gaze_direction = __levec3_to_cpu(combined->normalized_gaze);
		// flip to correct coordinate space
		gaze_direction.x *= -1;
		gaze_direction.z *= -1;

		struct xrt_vec3 gaze_point = __levec3_to_cpu(combined->gaze_point_3d);
		math_vec3_scalar_mul(1.0 / 1000.0, &gaze_point); // to meters
		// flip to correct coordinate space
		gaze_point.x *= -1;
		gaze_point.z *= -1;

		struct psvr2_et_combined_data *eye_data = &hmd->et_data.combined;

		if (combined->normalized_gaze_valid) {
			m_filter_euro_vec3_run(&eye_data->gaze_direction_filter, timestamp_ns, &gaze_direction,
			                       &eye_data->filtered_gaze_direction);
			math_vec3_normalize(&eye_data->filtered_gaze_direction);
		}

		eye_data->gaze_direction_valid = combined->normalized_gaze_valid;
		if (combined->normalized_gaze_valid) {
			hmd->et_data.valid_combined_gaze_count++;
		}
		eye_data->gaze_direction = gaze_direction;
		eye_data->gaze_point_valid = combined->gaze_point_valid;
		eye_data->gaze_point = gaze_point;
		eye_data->is_valid = combined->is_valid;
		eye_data->unk_float_8_valid = combined->unk_bool_7;
		eye_data->unk_float_8 = __lef32_to_cpu(combined->unk_float_8);
		eye_data->unk_float3_pair_valid = combined->unk_bool_9;
		eye_data->unk_float_12 = __levec3_to_cpu(combined->unk_float_12);
		eye_data->unk_float_15 = __levec3_to_cpu(combined->unk_float_15);
		eye_data->unk_float_18 = __levec3_to_cpu(combined->unk_float_18);
	}

	hmd->et_data.unk_float_4_valid = gaze_state.packet_data.unk_bool_9;
	hmd->et_data.unk_float_4 = __lef32_to_cpu(gaze_state.packet_data.unk_float_4);

	hmd->et_data.unk_float_5_valid = gaze_state.packet_data.unk_bool_10;
	hmd->et_data.unk_float_5 = __lef32_to_cpu(gaze_state.packet_data.unk_float_5);

	// Update the gaze direction. The Sony calibration blob gets us very
	// close, but a small user-specific angular bias can remain. Keep a simple
	// post-calibration correction here so OpenXR clients all see the same
	// corrected gaze pose rather than baking offsets into individual apps.
	float look_x_dir = atanf(hmd->et_data.combined.filtered_gaze_direction.x);
	float look_y_dir = atanf(hmd->et_data.combined.filtered_gaze_direction.y);

	const float deg_to_rad = (float)M_PI / 180.0f;
	float yaw = -look_x_dir * hmd->et_data.user_yaw_gain + hmd->et_data.user_yaw_offset_deg * deg_to_rad;
	float pitch = look_y_dir * hmd->et_data.user_pitch_gain + hmd->et_data.user_pitch_offset_deg * deg_to_rad;

	struct xrt_space_relation gaze_relation = {0};
	math_quat_from_euler_angles(&(struct xrt_vec3){.x = pitch, .y = yaw}, &gaze_relation.pose.orientation);
	gaze_relation.pose.position = (struct xrt_vec3){0};

	if (hmd->et_data.combined.gaze_direction_valid) {
		gaze_relation.relation_flags =
		    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
		    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT;
	}

	os_mutex_unlock(&hmd->et_data.data_mutex);

	m_relation_history_push(hmd->et_data.gaze_relation_history, &gaze_relation, timestamp_ns);
}

static void LIBUSB_CALL
gaze_xfer_cb(struct libusb_transfer *xfer)
{
	DRV_TRACE_MARKER();

	if (!psvr2_usb_xfer_continue(xfer, "Gaze")) {
		return;
	}

	// Handle gaze packet
	struct psvr2_hmd *hmd = xfer->user_data;
	if ((size_t)xfer->actual_length >= sizeof(struct pkt_gaze_state)) {
		PSVR2_TRACE(hmd, "Gaze - %d bytes", xfer->actual_length);
		PSVR2_TRACE_HEX(hmd, xfer->buffer, xfer->actual_length);

		process_gaze_packet(hmd, xfer->buffer, xfer->actual_length);
	} else {
		// hm?
		PSVR2_TRACE(hmd, "bad gaze - %d bytes", xfer->actual_length);
	}

	libusb_submit_transfer(xfer);
}

static void *
psvr2_eye_tracking_control_thread(void *usrptr)
{
	int result = 0;
	bool success;
	struct psvr2_hmd *hmd = (struct psvr2_hmd *)usrptr;

	const char *thread_name = "PSVR2 Eye Tracking Control";

	U_TRACE_SET_THREAD_NAME(thread_name);
	os_thread_name_self(thread_name);

#ifdef XRT_OS_LINUX
	// Try to raise priority of this thread.
	u_linux_try_to_set_realtime_priority_on_thread(hmd->log_level, thread_name);
#endif

	os_thread_helper_lock(&hmd->et_data.eye_tracking_thread);

	// uncomment this to be able to see if things are actually progressing as expected in a debugger, without having
	// to count yourself
	// #define TICK_DEBUG

#ifdef TICK_DEBUG
	int ticks = 0;
#endif

	while (os_thread_helper_is_running_locked(&hmd->et_data.eye_tracking_thread) && result >= 0) {
		os_thread_helper_unlock(&hmd->et_data.eye_tracking_thread);

		bool enable = hmd->et_data.want_enabled || hmd->et_data.force_enable;
#ifdef XRT_OS_OSX
		if (enable) {
			// Apply a newly saved correction on the existing control-thread cadence.
			psvr2_load_user_gaze_calibration(hmd);
		}
#endif

		enum psvr2_gaze_stream_subcommand subcmd =
		    enable ? PSVR2_GAZE_STREAM_SUBCMD_ENABLE : PSVR2_GAZE_STREAM_SUBCMD_DISABLE;

		// send keepalive for et, lasts some amount of seconds, we send it regularly to keep it on
		success = send_psvr2_control(hmd, PSVR2_REPORT_ID_SET_GAZE_STREAM, subcmd, NULL, 0);

		if (!success) {
			PSVR2_ERROR(hmd, "Failed to send gaze keepalive");
			return NULL;
		}

		hmd->et_data.enabled = enable;

		os_nanosleep(U_TIME_1S_IN_NS);

		os_thread_helper_lock(&hmd->et_data.eye_tracking_thread);
#ifdef TICK_DEBUG
		ticks += 1;
#endif
	}

	os_thread_helper_unlock(&hmd->et_data.eye_tracking_thread);

	return NULL;
}

void
psvr2_stop_et_thread(struct psvr2_hmd *hmd)
{
	// The minimal HMD path does not initialize the eye-tracking thread.
	if (hmd->et_data.eye_tracking_thread.initialized) {
		os_thread_helper_destroy(&hmd->et_data.eye_tracking_thread);
	}
}

void
psvr2_free_et_data(struct psvr2_hmd *hmd)
{
	u_var_remove_root(&hmd->et_data);

	m_relation_history_destroy(&hmd->et_data.gaze_relation_history);

	if (hmd->et_data.data_mutex_created) {
		os_mutex_destroy(&hmd->et_data.data_mutex);
		hmd->et_data.data_mutex_created = false;
	}

	// @note - the gaze USB transfer should have already been cancelled and freed by now in the main free function,
	// so we don't do that here, even if we init it in this file
}

static void
psvr2_abort_gaze_start(struct psvr2_hmd *hmd)
{
	if (hmd->gaze_xfer != NULL) {
		libusb_free_transfer(hmd->gaze_xfer);
		hmd->gaze_xfer = NULL;
	}
	if (hmd->et_data.data_mutex_created) {
		os_mutex_destroy(&hmd->et_data.data_mutex);
		hmd->et_data.data_mutex_created = false;
	}
}

int
psvr2_start_gaze_tracking(struct psvr2_hmd *hmd)
{
	int ret;

	if (hmd->et_data.gaze_relation_history == NULL) {
		m_relation_history_create(&hmd->et_data.gaze_relation_history);
		if (hmd->et_data.gaze_relation_history == NULL) {
			PSVR2_ERROR(hmd, "Could not create relation history");
			return -1;
		}
	}

	ret = os_mutex_init(&hmd->et_data.data_mutex);
	if (ret < 0) {
		PSVR2_ERROR(hmd, "Could not create mutex for eye tracking data");
		return ret;
	}
	hmd->et_data.data_mutex_created = true;
	psvr2_load_user_gaze_calibration(hmd);

	// Gaze endpoint
	hmd->gaze_xfer = libusb_alloc_transfer(0);
	if (hmd->gaze_xfer == NULL) {
		PSVR2_ERROR(hmd, "Could not alloc USB transfer for gaze data");
		psvr2_abort_gaze_start(hmd);
		return -1;
	}

	uint8_t *gaze_buf = U_TYPED_ARRAY_CALLOC(uint8_t, USB_GAZE_XFER_SIZE);
	if (gaze_buf == NULL) {
		PSVR2_ERROR(hmd, "Could not alloc buffer for gaze USB transfer");
		psvr2_abort_gaze_start(hmd);
		return -1;
	}

	libusb_fill_bulk_transfer(hmd->gaze_xfer, hmd->dev, LIBUSB_ENDPOINT_IN | PSVR2_GAZE_ENDPOINT, gaze_buf,
	                          USB_GAZE_XFER_SIZE, gaze_xfer_cb, hmd, 0);
	hmd->gaze_xfer->flags |= LIBUSB_TRANSFER_FREE_BUFFER;

	ret = libusb_submit_transfer(hmd->gaze_xfer);
	if (ret < 0) {
		PSVR2_ERROR(hmd, "Could not submit USB transfer for gaze data: %s", libusb_error_name(ret));
		psvr2_abort_gaze_start(hmd);
		return ret;
	}
	hmd->usb_active_xfers++;

	ret = os_thread_helper_init(&hmd->et_data.eye_tracking_thread);
	if (ret < 0) {
		PSVR2_ERROR(hmd, "Could not create thread for eye tracking keepalive");
		return -1;
	}

	FILE *eye_calib_file = u_file_open_file_in_config_dir_subpath("psvr2", "eye_calibration.bin", "r");

	if (eye_calib_file) {
		size_t file_size;
		char *contents = u_file_read_content(eye_calib_file, &file_size);

		if (contents != NULL) {
			ret = libusb_bulk_transfer(hmd->dev, LIBUSB_ENDPOINT_OUT | PSVR2_GAZE_INTERFACE,
			                           (uint8_t *)contents, file_size, NULL, 1000);
			if (ret < 0) {
				PSVR2_ERROR(hmd, "Could not send gaze calibration");
				free(contents);
				fclose(eye_calib_file);
				return -1;
			}

			hmd->et_data.calibration_loaded = true;
			PSVR2_DEBUG(hmd, "Loaded PS VR2 eye calibration blob (%zu bytes)", file_size);
			free(contents);
		}

		fclose(eye_calib_file);
	} else {
		PSVR2_WARN(hmd, "No PS VR2 eye calibration blob found; gaze packets may remain invalid");
	}

	ret = os_thread_helper_start(&hmd->et_data.eye_tracking_thread, psvr2_eye_tracking_control_thread, hmd);
	if (ret < 0) {
		PSVR2_ERROR(hmd, "Could not start gaze keepalive thread");
		return -1;
	}

	m_filter_euro_vec3_init(&hmd->et_data.combined.gaze_direction_filter, M_EURO_FILTER_EYE_TRACKING_FCMIN,
	                        M_EURO_FILTER_EYE_TRACKING_FCMIN_D, M_EURO_FILTER_EYE_TRACKING_BETA);

	u_var_add_root(&hmd->et_data, "PSVR2 Eye Tracker", true);

	u_var_add_bool(&hmd->et_data, &hmd->et_data.want_enabled, "Eye Tracking Wanted");
	u_var_add_bool(&hmd->et_data, &hmd->et_data.force_enable, "Force Enable Eye Tracking");
	u_var_add_bool(&hmd->et_data, &hmd->et_data.enabled, "Enabled");

	{
		u_var_add_gui_header(&hmd->et_data, NULL, "Eye Tracker Data");
		struct psvr2_et_data *et_data = &hmd->et_data;

		u_var_add_ro_i64_ns(et_data, &et_data->last_remote_report_sample_time_ns, "Timestamp");
		u_var_add_ro_u32(et_data, &et_data->last_remote_report_sample_time_us, "Raw Timestamp (us)");
		u_var_add_bool(et_data, &et_data->calibration_loaded, "Sony Calibration Loaded");
		u_var_add_bool(et_data, &et_data->user_calibration_loaded, "User Calibration Loaded");
		u_var_add_f32(et_data, &et_data->user_yaw_gain, "User Yaw Gain");
		u_var_add_f32(et_data, &et_data->user_yaw_offset_deg, "User Yaw Offset (deg)");
		u_var_add_f32(et_data, &et_data->user_pitch_gain, "User Pitch Gain");
		u_var_add_f32(et_data, &et_data->user_pitch_offset_deg, "User Pitch Offset (deg)");
		u_var_add_ro_u64(et_data, &et_data->packet_count, "Packets");
		u_var_add_ro_u64(et_data, &et_data->valid_combined_gaze_count, "Valid Combined Gaze");

		u_var_add_bool(et_data, &et_data->unk_float_4_valid, "unk_float_4 Valid");
		u_var_add_f32(et_data, &et_data->unk_float_4, "unk_float_4");

		u_var_add_bool(et_data, &et_data->unk_float_5_valid, "unk_float_5 Valid");
		u_var_add_f32(et_data, &et_data->unk_float_5, "unk_float_5");
	}

	for (size_t i = 0; i < ARRAY_SIZE(hmd->et_data.eyes); i++) {
		u_var_add_gui_header(&hmd->et_data, NULL, i == 0 ? "Left Eye" : "Right Eye");
		struct psvr2_et_eye_data *eye = &hmd->et_data.eyes[i];

		m_filter_euro_vec3_init(&eye->gaze_direction_filter, M_EURO_FILTER_EYE_TRACKING_FCMIN,
		                        M_EURO_FILTER_EYE_TRACKING_FCMIN_D, M_EURO_FILTER_EYE_TRACKING_BETA);


		u_var_add_bool(&hmd->et_data, &eye->blink_valid, "Blink Valid");
		u_var_add_bool(&hmd->et_data, &eye->blink, "Blink");

		u_var_add_bool(&hmd->et_data, &eye->pupil_diameter_valid, "Pupil Diameter Valid");
		u_var_add_f32(&hmd->et_data, &eye->pupil_diameter, "Pupil Diameter (meters)");

		u_var_add_bool(&hmd->et_data, &eye->gaze_direction_valid, "Gaze Direction Valid");
		u_var_add_vec3_f32(&hmd->et_data, &eye->gaze_direction, "Gaze Direction");
		u_var_add_vec3_f32(&hmd->et_data, &eye->filtered_gaze_direction, "Filtered Gaze Direction");

		u_var_add_bool(&hmd->et_data, &eye->gaze_point_valid, "Gaze Point Valid");
		u_var_add_vec3_f32(&hmd->et_data, &eye->gaze_point, "Gaze Point");

		u_var_add_bool(&hmd->et_data, &eye->unk_float_2_valid, "unk_float_2 Valid");
		u_var_add_ro_vec2_f32(&hmd->et_data, &eye->unk_float_2, "unk_float_2");

		u_var_add_bool(&hmd->et_data, &eye->unk_float_4_valid, "unk_float_4 Valid");
		u_var_add_ro_vec2_f32(&hmd->et_data, &eye->unk_float_4, "unk_float_4");
	}

	{
		u_var_add_gui_header(&hmd->et_data, NULL, "Combined Eye Data");
		struct psvr2_et_combined_data *combined = &hmd->et_data.combined;

		u_var_add_bool(&hmd->et_data, &combined->gaze_point_valid, "Gaze Direction Valid");
		u_var_add_vec3_f32(&hmd->et_data, &combined->gaze_direction, "Gaze Direction");
		u_var_add_vec3_f32(&hmd->et_data, &combined->filtered_gaze_direction, "Filtered Gaze Direction");

		u_var_add_bool(&hmd->et_data, &combined->gaze_point_valid, "Gaze Point Valid");
		u_var_add_vec3_f32(&hmd->et_data, &combined->gaze_point, "Gaze Point");

		u_var_add_bool(&hmd->et_data, &combined->is_valid, "Valid");

		u_var_add_bool(&hmd->et_data, &combined->unk_float_8_valid, "unk_float_8 Valid");
		u_var_add_f32(&hmd->et_data, &combined->unk_float_8, "unk_float_8");

		u_var_add_bool(&hmd->et_data, &combined->unk_float3_pair_valid, "unk_float3_pair Valid");
		u_var_add_vec3_f32(&hmd->et_data, &combined->unk_float_12, "unk_float_12");
		u_var_add_vec3_f32(&hmd->et_data, &combined->unk_float_15, "unk_float_15");
		u_var_add_vec3_f32(&hmd->et_data, &combined->unk_float_18, "unk_float_18");
	}

	return 0;
}

xrt_result_t
psvr2_get_face_tracking(struct xrt_device *xdev,
                        enum xrt_input_name facial_expression_type,
                        int64_t at_timestamp_ns,
                        struct xrt_facial_expression_set *out_value)
{
	xrt_result_t result = XRT_SUCCESS;

	struct psvr2_hmd *hmd = psvr2_hmd(xdev);

	os_mutex_lock(&hmd->et_data.data_mutex);

	// @todo: store a history of facial sample data to be able to interpolate/extrapolate to at_timestamp_ns
	//        for now, let's just always use the latest data

	timepoint_ns latest_local_sample_time_ns = hmd->et_data.last_remote_report_sample_time_ns + hmd->hw2mono_vts;

	bool gaze_directions_valid = true;
	float confidence[2];
	float blink[2];
	struct xrt_vec3 gaze_directions[2];

	for (int i = 0; i < 2; i++) {
		struct psvr2_et_eye_data *eye = &hmd->et_data.eyes[i];

		confidence[i] = 1.0f;
		blink[i] = (float)eye->blink_interp;
		gaze_directions[i] = eye->filtered_gaze_direction;

		if (!eye->blink_valid) {
			confidence[i] *= 0.25f;
		}

		if (!eye->gaze_direction_valid) {
			confidence[i] *= 0.66f;

			// if the per-eye gaze dir isn't valid, pull from the combined data
			gaze_directions[i] = hmd->et_data.combined.filtered_gaze_direction;

			// no per eye or combined gaze data :c
			// we'll still set it based on the combined gaze data, since that *more frequently* has
			// more up to date info (since it will still work with only one eye open)
			if (!hmd->et_data.combined.gaze_direction_valid) {
				confidence[i] *= 0.66f;
				gaze_directions_valid = false;
			}
		}
	}

	switch (facial_expression_type) {
	case XRT_INPUT_ANDROID_FACE_TRACKING: {
		if (!hmd->et_data.processed_sample_packet || !hmd->et_data.enabled) {
			out_value->face_expression_set_android = (struct xrt_facial_expression_set_android){
			    .state = XRT_FACE_TRACKING_STATE_STOPPED_ANDROID,
			    .is_valid = false,
			};

			break;
		}

		out_value->face_expression_set_android = (struct xrt_facial_expression_set_android){
		    .parameters =
		        {
		            [XRT_FACE_PARAMETER_INDICES_EYES_CLOSED_L_ANDROID] = blink[0],
		            [XRT_FACE_PARAMETER_INDICES_EYES_CLOSED_R_ANDROID] = blink[1],
		            [XRT_FACE_PARAMETER_INDICES_EYES_LOOK_LEFT_L_ANDROID] = MAX(0, -gaze_directions[0].x),
		            [XRT_FACE_PARAMETER_INDICES_EYES_LOOK_LEFT_R_ANDROID] = MAX(0, -gaze_directions[1].x),
		            [XRT_FACE_PARAMETER_INDICES_EYES_LOOK_RIGHT_L_ANDROID] = MAX(0, gaze_directions[0].x),
		            [XRT_FACE_PARAMETER_INDICES_EYES_LOOK_RIGHT_R_ANDROID] = MAX(0, gaze_directions[1].x),
		            [XRT_FACE_PARAMETER_INDICES_EYES_LOOK_DOWN_L_ANDROID] = MAX(0, -gaze_directions[0].y),
		            [XRT_FACE_PARAMETER_INDICES_EYES_LOOK_DOWN_R_ANDROID] = MAX(0, -gaze_directions[1].y),
		            [XRT_FACE_PARAMETER_INDICES_EYES_LOOK_UP_L_ANDROID] = MAX(0, gaze_directions[0].y),
		            [XRT_FACE_PARAMETER_INDICES_EYES_LOOK_UP_R_ANDROID] = MAX(0, gaze_directions[1].y),
		        },
		    .region_confidences =
		        {
		            [XRT_FACE_CONFIDENCE_REGIONS_LOWER_ANDROID] = 0.0f,
		            [XRT_FACE_CONFIDENCE_REGIONS_LEFT_UPPER_ANDROID] = confidence[0],
		            [XRT_FACE_CONFIDENCE_REGIONS_RIGHT_UPPER_ANDROID] = confidence[1],
		        },
		    .state = hmd->et_data.enabled ? XRT_FACE_TRACKING_STATE_TRACKING_ANDROID
		                                  : XRT_FACE_TRACKING_STATE_STOPPED_ANDROID,
		    .sample_time_ns = latest_local_sample_time_ns,
		    .is_valid = true,
		};
		break;
	}
	case XRT_INPUT_FB_FACE_TRACKING2_VISUAL: {
		if (!hmd->et_data.processed_sample_packet || !hmd->et_data.enabled) {
			out_value->face_expression_set2_fb = (struct xrt_facial_expression_set2_fb){
			    .data_source = XRT_FACE_TRACKING_DATA_SOURCE2_VISUAL_FB,
			    .is_valid = false,
			};

			break;
		}

		out_value->face_expression_set2_fb = (struct xrt_facial_expression_set2_fb){
		    .weights =
		        {
		            [XRT_FACE_EXPRESSION2_EYES_CLOSED_L_FB] = blink[0],
		            [XRT_FACE_EXPRESSION2_EYES_CLOSED_R_FB] = blink[1],
		            [XRT_FACE_EXPRESSION2_EYES_LOOK_LEFT_L_FB] = MAX(0, -gaze_directions[0].x),
		            [XRT_FACE_EXPRESSION2_EYES_LOOK_LEFT_R_FB] = MAX(0, -gaze_directions[1].x),
		            [XRT_FACE_EXPRESSION2_EYES_LOOK_RIGHT_L_FB] = MAX(0, gaze_directions[0].x),
		            [XRT_FACE_EXPRESSION2_EYES_LOOK_RIGHT_R_FB] = MAX(0, gaze_directions[1].x),
		            [XRT_FACE_EXPRESSION2_EYES_LOOK_DOWN_L_FB] = MAX(0, -gaze_directions[0].y),
		            [XRT_FACE_EXPRESSION2_EYES_LOOK_DOWN_R_FB] = MAX(0, -gaze_directions[1].y),
		            [XRT_FACE_EXPRESSION2_EYES_LOOK_UP_L_FB] = MAX(0, gaze_directions[0].y),
		            [XRT_FACE_EXPRESSION2_EYES_LOOK_UP_R_FB] = MAX(0, gaze_directions[1].y),
		        },
		    .confidences =
		        {
		            [XRT_FACE_CONFIDENCE2_LOWER_FACE_FB] = 0.0f,
		            [XRT_FACE_CONFIDENCE2_UPPER_FACE_FB] = (confidence[0] + confidence[1]) / 2.0f,
		        },
		    .data_source = XRT_FACE_TRACKING_DATA_SOURCE2_VISUAL_FB,
		    .sample_time_ns = latest_local_sample_time_ns,
		    .is_valid = true,
		    .is_eye_following_blendshapes_valid = gaze_directions_valid,
		};
		break;
	}
	case XRT_INPUT_HTC_EYE_FACE_TRACKING: {
		if (!hmd->et_data.processed_sample_packet || !hmd->et_data.enabled) {
			out_value->eye_expression_set_htc = (struct xrt_facial_eye_expression_set_htc){
			    .base =
			        {
			            .is_active = false,
			        },
			};

			break;
		}

		out_value->eye_expression_set_htc = (struct xrt_facial_eye_expression_set_htc){
		    .base =
		        {
		            .is_active = true,
		            .sample_time_ns = latest_local_sample_time_ns,
		        },
		    .expression_weights =
		        {
		            [XRT_EYE_EXPRESSION_LEFT_BLINK_HTC] = blink[0],
		            [XRT_EYE_EXPRESSION_RIGHT_BLINK_HTC] = blink[1],
		        },
		};

		break;
	}
	default: result = XRT_ERROR_INPUT_UNSUPPORTED; break;
	}

	os_mutex_unlock(&hmd->et_data.data_mutex);

	return result;
}
