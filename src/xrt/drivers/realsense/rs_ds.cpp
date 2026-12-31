// Copyright 2026, Beyley Cardellio
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Realsense data source, tailored for use with the constellation tracker.
 * @author Beyley Cardellio <ep1cm1n10n123@gmail.com>
 * @ingroup drv_realsense
 *
 * Tested against an 435i, but should work with any realsense camera that
 * has an IR image sensor.
 */

#include "math/m_api.h"

#include "os/os_time.h"

#include "util/u_catch_guard.hpp"
#include "util/u_logging.h"
#include "util/u_misc.h"
#include "util/u_pretty_print.h"
#include "util/u_time.h"
#include "util/u_trace_marker.h"
#include "util/u_var.h"

#include "b_timing_source.h"

#include "rs_interface.h"
#include "rs_ds.hpp"

#include <algorithm>
#include <cassert>
#include <cinttypes>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <utility>


namespace xrt::drivers::realsense {

//! How often the device clock is probed while streaming.
constexpr time_duration_ns probe_interval_ns = 50 * U_TIME_1MS_IN_NS;

/*!
 * Probes with a longer round trip are dropped.
 *
 * Round trips are usually ~200us, with a tail out to ~10ms. The slow ones bound the clock
 * offset too loosely to tighten the intersection, and would make a poor first estimate.
 */
constexpr time_duration_ns max_probe_rtt_ns = 1 * U_TIME_1MS_IN_NS;

/*!
 * New estimates further than this from the current correction are jumped to instead of eased towards.
 *
 * Covers the first estimate, and a different stream starting to dominate the tracker (~8ms).
 */
constexpr time_duration_ns correction_snap_ns = 1 * U_TIME_1MS_IN_NS;

//! The device is assumed to not support reading its clock after this many failures in a row.
constexpr uint32_t max_probe_failures_in_row = 10;

/*
 *
 * Methods
 *
 */

static bool
toXrtFormat(rs2_format format, xrt_format *out_format)
{
	switch (format) {
	case RS2_FORMAT_Y8: *out_format = XRT_FORMAT_L8; return true;
	case RS2_FORMAT_UYVY: *out_format = XRT_FORMAT_UYVY422; return true;
	case RS2_FORMAT_YUYV: *out_format = XRT_FORMAT_YUYV422; return true;
	case RS2_FORMAT_RGB8: *out_format = XRT_FORMAT_R8G8B8; return true;
	case RS2_FORMAT_RGBA8: *out_format = XRT_FORMAT_R8G8B8A8; return true;
	case RS2_FORMAT_MJPEG: *out_format = XRT_FORMAT_MJPEG; return true;
	default: return false;
	}
}

//! The mode of a video profile with a format we can map, see @ref filterProfiles.
static xrt_fs_mode
toMode(const rs2::stream_profile &profile)
{
	const auto video_profile = profile.as<rs2::video_stream_profile>();

	xrt_fs_mode mode = {
	    .width = static_cast<uint32_t>(video_profile.width()),
	    .height = static_cast<uint32_t>(video_profile.height()),
	    .format = XRT_FORMAT_L8,
	    .stereo_format = XRT_STEREO_FORMAT_NONE,
	};
	toXrtFormat(video_profile.format(), &mode.format);
	return mode;
}

static bool
sameMode(const xrt_fs_mode &lhs, const xrt_fs_mode &rhs)
{
	return lhs.width == rhs.width && lhs.height == rhs.height && lhs.format == rhs.format;
}

//! Filters out profiles Monado itself can't support in it's interfaces.
static bool
filterProfiles(const rs2::stream_profile &profile)
{
	// Not a video profile.
	if (!profile.template is<rs2::video_stream_profile>()) {
		return true;
	}

	// non-IR
	if (profile.stream_type() != RS2_STREAM_INFRARED) {
		return true;
	}

	// No monado equivalent
	xrt_format format;
	return !toXrtFormat(profile.format(), &format);
}

Context *
createContext(xrt_frame_context *xfctx)
{
	std::unique_ptr<Context> context = std::make_unique<Context>(xfctx);

	return context.release();
}

//! Largest resolution first, then highest framerate.
static bool
sortProfiles(const rs2::stream_profile &lhs, const rs2::stream_profile &rhs)
{
	const int lhs_width = lhs.as<rs2::video_stream_profile>().width();
	const int rhs_width = rhs.as<rs2::video_stream_profile>().width();

	return lhs_width != rhs_width ? lhs_width > rhs_width : lhs.fps() > rhs.fps();
}

/*
 *
 * DeviceClock implementations
 *
 */

DeviceClock::DeviceClock() : lock(), clock_extender()
{
	this->tracker = m_clock_windowed_skew_tracker_alloc(128);
}

DeviceClock::~DeviceClock()
{
	if (this->tracker) {
		m_clock_windowed_skew_tracker_destroy(this->tracker);
	}
}

void
DeviceClock::reset()
{
	std::unique_lock<os::Mutex> lock(this->lock);

	this->clock_extender = {};
	m_clock_windowed_skew_tracker_reset(this->tracker);

	// Measured against the old tracker estimate.
	this->have_correction = false;
	this->probe_window_count = 0;
}

timepoint_ns
DeviceClock::push(timepoint_ns local_ns, uint32_t device_us)
{
	std::unique_lock<os::Mutex> lock(this->lock);

	timepoint_ns delta = m_clock_bit_extender_update(&this->clock_extender, device_us, U_TIME_1US_IN_NS);

	timepoint_ns device_ns = this->clock_extender.clock;
	if (delta != 0) {
		m_clock_windowed_skew_tracker_push(this->tracker, local_ns, device_ns);
	}
	return device_ns;
}

bool
DeviceClock::toLocal(timepoint_ns device_ns, timepoint_ns *out_local_ns)
{
	std::unique_lock<os::Mutex> lock(this->lock);
	if (!m_clock_windowed_skew_tracker_to_local(this->tracker, device_ns, out_local_ns)) {
		return false;
	}

	// Without a correction (not probed yet, or unsupported) this stays the earliest arrival time.
	if (this->have_correction && this->apply_correction) {
		*out_local_ns -= this->correction_ns;
	}
	return true;
}

void
DeviceClock::addProbe(timepoint_ns t0_ns, timepoint_ns t1_ns, uint32_t device_us)
{
	std::unique_lock<os::Mutex> lock(this->lock);

	this->last_probe_rtt_ns = t1_ns - t0_ns;
	if (this->last_probe_rtt_ns > max_probe_rtt_ns) {
		return;
	}

	// No samples have been pushed yet, so there is no estimate to measure.
	time_duration_ns skew_ns;
	if (!m_clock_windowed_skew_tracker_get_skew(this->tracker, &skew_ns)) {
		return;
	}

	// Put the probe on the samples' timeline, without moving the extender for the samples.
	const timepoint_ns device_ns = m_clock_bit_extender_peek(&this->clock_extender, device_us, U_TIME_1US_IN_NS);

	// The clock was read somewhere within [t0, t1], and truncated to whole microseconds, so the true offset
	// (local = device + offset) is within [t0 - device - 1us, t1 - device]. The tracker estimates
	// local = device + skew, so its error (skew - offset) is within:
	const ProbeBracket bracket = {
	    .lo = skew_ns - (t1_ns - device_ns),
	    .hi = skew_ns - (t0_ns - device_ns - U_TIME_1US_IN_NS),
	};

	// The error stays constant while the same streams feed the tracker, so every bracket should overlap.
	// One that doesn't means the error changed (tracker reset, or another stream now dominates it), start over.
	if (this->probe_window_count > 0 &&
	    (bracket.hi < this->probe_intersection.lo || bracket.lo > this->probe_intersection.hi)) {
		this->probe_window_count = 0;
	}

	this->probe_window[this->probe_window_pos] = bracket;
	this->probe_window_pos = (this->probe_window_pos + 1) % probe_window_size;
	this->probe_window_count = std::min(this->probe_window_count + 1, probe_window_size);

	// Every bracket holds the error, so it's within their intersection.
	ProbeBracket intersection = {
	    .lo = std::numeric_limits<time_duration_ns>::min(),
	    .hi = std::numeric_limits<time_duration_ns>::max(),
	};
	for (size_t i = 0; i < this->probe_window_count; i++) {
		const size_t index = (this->probe_window_pos + probe_window_size - 1 - i) % probe_window_size;
		intersection.lo = std::max(intersection.lo, this->probe_window[index].lo);
		intersection.hi = std::min(intersection.hi, this->probe_window[index].hi);
	}
	this->probe_intersection = intersection;
	this->correction_bracket_ns = intersection.hi - intersection.lo;

	const time_duration_ns estimate_ns = intersection.lo + (intersection.hi - intersection.lo) / 2;
	const time_duration_ns difference_ns = estimate_ns - this->correction_ns;
	if (!this->have_correction || difference_ns > correction_snap_ns || difference_ns < -correction_snap_ns) {
		this->correction_ns = estimate_ns;
		this->have_correction = true;
	} else {
		// Ease in, so the estimate's small steps as the window changes don't show up as timestamp jitter.
		this->correction_ns += difference_ns / 16;
	}
}

/*
 *
 * Device implementations
 *
 */

Device::Device(const rs2::context &context, const rs2::device &device) : context(context), device(device)
{
	this->name = "Realsense";
	if (device.supports(RS2_CAMERA_INFO_NAME)) {
		this->name = device.get_info(RS2_CAMERA_INFO_NAME);
	}

	this->serial = "N/A";
	if (device.supports(RS2_CAMERA_INFO_SERIAL_NUMBER)) {
		this->serial = device.get_info(RS2_CAMERA_INFO_SERIAL_NUMBER);
	}

	this->origin_profile = findOriginProfile();

	if (os_thread_helper_init(&this->probe_thread) != 0) {
		throw std::runtime_error("Failed to init clock probe thread helper");
	}

	u_var_add_root(this, "Realsense Device", true);
	u_var_add_ro_text(this, this->serial.c_str(), "Serial");
	u_var_add_bool(this, &this->clock.apply_correction, "Apply latency correction");
	u_var_add_ro_i64_ns(this, &this->clock.correction_ns, "Latency correction");
	u_var_add_ro_i64_ns(this, &this->clock.correction_bracket_ns, "Latency correction bracket");
	u_var_add_ro_i64_ns(this, &this->clock.last_probe_rtt_ns, "Last clock probe round trip");
}

Device::~Device()
{
	u_var_remove_root(this);

	// Stops the thread if it's still running.
	os_thread_helper_destroy(&this->probe_thread);
}

rs2::stream_profile
Device::findOriginProfile() const
{
	rs2::stream_profile first_infrared;
	for (const auto &sensor : this->device.query_sensors()) {
		try {
			for (const auto &profile : sensor.get_stream_profiles()) {
				// The IMU's streams share one frame.
				if (profile.stream_type() == RS2_STREAM_ACCEL) {
					return profile;
				}

				if (profile.stream_type() == RS2_STREAM_INFRARED &&
				    (!first_infrared || profile.stream_index() < first_infrared.stream_index())) {
					first_infrared = profile;
				}
			}
		} catch (const std::exception &e) {
			U_LOG_W("Skipping a sensor of %s while finding the origin: %s", this->name.c_str(), e.what());
		}
	}
	return first_infrared;
}

bool
Device::startClockProbe()
{
	return os_thread_helper_start(&this->probe_thread, clockProbeThread, this) == 0;
}

void
Device::sensorStarted()
{
	os_thread_helper_lock(&this->probe_thread);

	// The clock is shared, so only reset it if no other sensor is using it.
	if (this->streaming_sensor_count == 0) {
		this->clock.reset();
	}
	this->streaming_sensor_count++;

	os_thread_helper_signal_locked(&this->probe_thread);
	os_thread_helper_unlock(&this->probe_thread);
}

void
Device::sensorStopped()
{
	os_thread_helper_lock(&this->probe_thread);
	assert(this->streaming_sensor_count > 0);
	this->streaming_sensor_count--;
	os_thread_helper_unlock(&this->probe_thread);
}

void *
Device::clockProbeThread(void *ptr)
{
	static_cast<Device *>(ptr)->runClockProbe();
	return nullptr;
}

void
Device::runClockProbe()
{
	const char *thread_name = "Realsense clock probe";
	U_TRACE_SET_THREAD_NAME(thread_name);
	os_thread_name_self(thread_name);

	uint32_t failures_in_row = 0;

	os_thread_helper_lock(&this->probe_thread);
	while (os_thread_helper_is_running_locked(&this->probe_thread)) {
		// Nothing feeds the tracker while no sensor streams, so there would be nothing to compare against.
		if (this->streaming_sensor_count == 0) {
			os_thread_helper_wait_locked(&this->probe_thread);
			continue;
		}
		os_thread_helper_unlock(&this->probe_thread);

		try {
			const timepoint_ns t0_ns = os_monotonic_get_ns();
			const double device_ms = this->device.get_device_time_ms();
			const timepoint_ns t1_ns = os_monotonic_get_ns();

			// The device clock is a 32-bit microsecond counter, which librealsense returns in milliseconds.
			this->clock.addProbe(t0_ns, t1_ns, static_cast<uint32_t>(std::llround(device_ms * 1000.0)));
			failures_in_row = 0;
		} catch (const std::exception &e) {
			if (++failures_in_row >= max_probe_failures_in_row) {
				U_LOG_W(
				    "Failed to read the clock of %s %s %u times in a row, timestamps will not be "
				    "latency corrected: %s",
				    this->name.c_str(), this->serial.c_str(), failures_in_row, e.what());
				break;
			}
		}

		os_nanosleep(probe_interval_ns);
		os_thread_helper_lock(&this->probe_thread);
	}

	if (failures_in_row >= max_probe_failures_in_row) {
		// Gave up, idle until stopped so the thread is still joined normally.
		os_thread_helper_lock(&this->probe_thread);
		while (os_thread_helper_is_running_locked(&this->probe_thread)) {
			os_thread_helper_wait_locked(&this->probe_thread);
		}
	}
	os_thread_helper_unlock(&this->probe_thread);
}

std::vector<std::shared_ptr<FrameSensor>>
Device::frameSensors() const
{
	std::vector<std::shared_ptr<FrameSensor>> frame_sensors;
	for (const auto &sensor : this->sensors) {
		if (auto frame_sensor = std::dynamic_pointer_cast<FrameSensor>(sensor)) {
			frame_sensors.push_back(std::move(frame_sensor));
		}
	}
	return frame_sensors;
}

void
Device::close()
{
	// Stop probing first, so it isn't talking to the device while the sensors close.
	os_thread_helper_stop_and_wait(&this->probe_thread);

	for (auto &sensor : this->sensors) {
		sensor->close();
	}

	// Sensors hold a reference to us, so drop them to break the cycle.
	this->sensors.clear();
}

/*
 *
 * Sensor implementations
 *
 */

Sensor::Sensor(xrt_frame_context *xfctx, std::shared_ptr<Device> device, const rs2::sensor &sensor)
    : device(std::move(device)), sensor(sensor), lock()
{
	xrt_result_t xret = b_timing_source_create(xfctx, &this->timing_event_sink, &this->timing_event_source);
	if (xret != XRT_SUCCESS) {
		throw std::runtime_error("Got " + std::string(u_str_xrt_result(xret)) +
		                         " when trying to create b_timing_source");
	}
}

bool
Sensor::refSensor()
{
	std::unique_lock<os::Mutex> lock(this->lock);

	// Not configured with a mode yet.
	if (!this->is_open) {
		return false;
	}

	if (refcount == 0) {
		this->configureSensor();

		// Resets the clock, so must be before any frames arrive.
		this->device->sensorStarted();

		try {
			this->sensor.start([this](rs2::frame f) { this->onFrame(f); });
		} catch (...) {
			this->device->sensorStopped();
			throw;
		}
	}

	// Up the refcount only after the stream successfully starts
	refcount++;

	return true;
}

void
Sensor::unrefSensor()
{
	std::unique_lock<os::Mutex> lock(this->lock);

	// Already stopped by close(), which drops all references.
	if (this->refcount == 0) {
		return;
	}

	if (--this->refcount == 0) {
		try {
			this->sensor.stop();
		} catch (const std::exception &e) {
			U_LOG_W("Failed to stop a sensor of %s: %s", this->device->name.c_str(), e.what());
		}
		this->onStopped();
		this->device->sensorStopped();
	}
}

void
Sensor::close()
{
	std::unique_lock<os::Mutex> lock(this->lock);

	// Stopping a sensor that isn't streaming throws.
	if (this->refcount > 0) {
		try {
			this->sensor.stop();
		} catch (const std::exception &e) {
			U_LOG_W("Failed to stop a sensor of %s: %s", this->device->name.c_str(), e.what());
		}
		this->refcount = 0;
	}
	if (this->is_open) {
		try {
			this->sensor.close();
		} catch (const std::exception &e) {
			U_LOG_W("Failed to close a sensor of %s: %s", this->device->name.c_str(), e.what());
		}
		this->is_open = false;
	}
}

/*
 *
 * FrameSensor implementations
 *
 */

FrameSensor::FrameSensor(xrt_frame_context *xfctx, std::shared_ptr<Device> device, const rs2::sensor &sensor)
    : Sensor(xfctx, std::move(device), sensor)
{}

void
FrameSensor::onFrame(rs2::frame &f)
try {
	timepoint_ns now_ns = os_monotonic_get_ns();

	const auto timestamp_domain = f.get_frame_timestamp_domain();
	if (timestamp_domain != RS2_TIMESTAMP_DOMAIN_HARDWARE_CLOCK) {
		U_LOG_D("Unsupported timestamp domain: %s", rs2_timestamp_domain_to_string(timestamp_domain));
		return;
	}

	uint32_t device_timestamp_us = static_cast<uint32_t>(f.get_frame_metadata(RS2_FRAME_METADATA_FRAME_TIMESTAMP));

	timepoint_ns device_timestamp_ns = this->device->clock.push(now_ns, device_timestamp_us);

	timepoint_ns local_frame_timestamp_ns;
	if (!this->device->clock.toLocal(device_timestamp_ns, &local_frame_timestamp_ns)) {
		return;
	}

	for (auto data_source : this->frame_sources) {
		data_source->handleFrame(f, local_frame_timestamp_ns);
	}
}
U_CATCH_GUARDS_VOID

void
FrameSensor::configureSensor()
{
	if (this->sensor.supports(RS2_OPTION_EXPOSURE)) {
		//! @todo expose to caller
		this->sensor.set_option(RS2_OPTION_EXPOSURE, 500.0f);
	}

	// global time, required to be disabled.
	this->sensor.set_option(RS2_OPTION_GLOBAL_TIME_ENABLED, 0.0f);

	if (this->sensor.supports(RS2_OPTION_EMITTER_ENABLED)) {
		// Disable laser, we don't need it.
		this->sensor.set_option(RS2_OPTION_EMITTER_ENABLED, 0);
	}
}

void
FrameSensor::onStopped()
{
	// Frame numbers start over.
	this->latest_sequence_id = 0;
}

std::vector<rs2::stream_profile>
FrameSensor::profilesForMode(const xrt_fs_mode &mode) const
{
	std::vector<rs2::stream_profile> profiles;
	for (const FrameSource *source : this->frame_sources) {
		auto it = std::find_if(               //
		    this->available_profiles.begin(), //
		    this->available_profiles.end(),   //
		    [&](const rs2::stream_profile &profile) {
			    return profile.stream_index() == source->stream_index && sameMode(toMode(profile), mode);
		    });

		if (it == this->available_profiles.end()) {
			return {};
		}
		profiles.push_back(*it);
	}
	return profiles;
}

std::vector<xrt_fs_mode>
FrameSensor::modes() const
{
	std::vector<xrt_fs_mode> modes;
	for (const auto &profile : this->available_profiles) {
		const xrt_fs_mode mode = toMode(profile);
		const bool seen = std::any_of(      //
		    modes.begin(),                  //
		    modes.end(),                    //
		    [&](const xrt_fs_mode &other) { //
			    return sameMode(mode, other);
		    });

		if (!seen && !profilesForMode(mode).empty()) {
			modes.push_back(mode);
		}
	}
	return modes;
}

uint32_t
FrameSensor::framerate(const xrt_fs_mode &mode) const
{
	int fps = std::numeric_limits<int>::max();
	for (const auto &profile : profilesForMode(mode)) {
		fps = std::min(fps, profile.fps());
	}
	return static_cast<uint32_t>(fps);
}

bool
FrameSensor::configureMode(const xrt_fs_mode &mode)
{
	std::unique_lock<os::Mutex> lock(this->lock);
	if (this->refcount > 0) {
		return false;
	}

	const auto profiles = profilesForMode(mode);

	if (this->is_open) {
		this->sensor.close();
		this->is_open = false;
		for (FrameSource *source : this->frame_sources) {
			source->profile.reset();
		}
	}

	this->sensor.open(profiles);
	this->is_open = true;

	for (size_t i = 0; i < profiles.size(); i++) {
		this->frame_sources[i]->profile = profiles[i].as<rs2::video_stream_profile>();
		this->frame_sources[i]->format = mode.format;
	}

	return true;
}

/*
 *
 * DataSource implementations
 *
 */

FrameSource::FrameSource(xrt_frame_context *xfctx, std::shared_ptr<FrameSensor> &frame_sensor, int stream_index)
    : frame_sensor(frame_sensor), stream_index(stream_index)
{
	xrt_result_t xret = b_frame_source_create(xfctx, &this->target_sink, &this->frame_source);
	if (xret != XRT_SUCCESS) {
		throw std::runtime_error("Got error " + std::string(u_str_xrt_result(xret)) + " creating frame source");
	}

	u_sink_debug_init(&this->debug_sink);

	u_var_add_root(this, "Realsense Data Source", true);
	u_var_add_sink_debug(this, &this->debug_sink, "Debug sink");
}

FrameSource::~FrameSource()
{
	// Must be removed before the debug sink is destroyed, otherwise u_var visitors will touch a dead sink.
	u_var_remove_root(this);

	u_sink_debug_destroy(&this->debug_sink);
}

void
FrameSource::handleFrame(rs2::frame &f, timepoint_ns local_frame_timestamp_ns)
{
	// Not our frame.
	if (f.get_profile().stream_index() != this->stream_index) {
		return;
	}

	uint64_t sequence_id = static_cast<uint64_t>(f.get_frame_number());

	const auto vf = f.as<rs2::video_frame>();

	const rs2_frame_metadata_value required_metadata[] = {
	    RS2_FRAME_METADATA_ACTUAL_EXPOSURE,
	    RS2_FRAME_METADATA_SENSOR_TIMESTAMP,
	    RS2_FRAME_METADATA_FRAME_TIMESTAMP,
	};

	for (auto required : required_metadata) {
		if (!f.supports_frame_metadata(required)) {
			U_LOG_D("Got frame that doesn't support metadata %s. Dropping frame.",
			        rs2_frame_metadata_value_to_string(required));

			return;
		}
	}

	// how long was exposure
	const time_duration_ns actual_exposure_width_ns =
	    f.get_frame_metadata(RS2_FRAME_METADATA_ACTUAL_EXPOSURE) * U_TIME_1US_IN_NS;

	// middle of exposure time in device time
	const uint32_t sensor_timestamp_device_us =
	    static_cast<uint32_t>(f.get_frame_metadata(RS2_FRAME_METADATA_SENSOR_TIMESTAMP));
	// frame timestamp in device time
	const uint32_t frame_timestamp_device_us =
	    static_cast<uint32_t>(f.get_frame_metadata(RS2_FRAME_METADATA_FRAME_TIMESTAMP));
	/*!
	 * calculate the offset between the frame timestamp and the sensor timestamp, to get the center of
	 * exposure from our converted timestamp, which itself gives the frame timestamp
	 *
	 * @note do math in unsigned 32-bit space so overflows are not UB, but cast back to signed for the offset
	 *       result. we're handling possible negatives, hence the signed output.
	 */
	const time_duration_ns frame_to_sensor_offset_ns =
	    static_cast<int32_t>(sensor_timestamp_device_us - frame_timestamp_device_us) * U_TIME_1US_IN_NS;

	timepoint_ns local_exposure_middle_timestamp_ns = local_frame_timestamp_ns + frame_to_sensor_offset_ns;

	timepoint_ns local_exposure_start_timestamp_ns =
	    local_exposure_middle_timestamp_ns - (actual_exposure_width_ns / 2);

	U_LOG_T("Start of exposure (monotonic): %" PRIi64 " ns", local_exposure_start_timestamp_ns);

	// nominal frame period from the stream profile, 0 if unknown
	// const int fps = this->profile.fps();
	// const uint64_t frame_period_ns = fps > 0 ? U_TIME_1S_IN_NS / static_cast<uint64_t>(fps) : 0;

	// Send a new timing event if the sequence ID has increased
	if (sequence_id > this->frame_sensor->latest_sequence_id) {
		t_timing_event timing_event = {
		    .type = T_TIMING_EVENT_TYPE_CAMERA_EXPOSURE_START,
		    .camera_exposure_start =
		        {
		            .sequence_id = sequence_id,
		            .timestamp_ns = local_exposure_start_timestamp_ns,
		            .frame_period_ns = 0, // @todo compute this using the clock skew + frame_period_ns?
		            .exposure_time_ns = static_cast<uint64_t>(actual_exposure_width_ns),
		        },
		};
		t_timing_event_sink_push_timing_event(this->frame_sensor->timing_event_sink, &timing_event);
		this->frame_sensor->latest_sequence_id = sequence_id;
	}

	f.keep();

	// Hold a permanent reference to the frame
	rs2_frame_add_ref(f.get(), nullptr);
	xrt_frame *xf = U_TYPED_CALLOC(xrt_frame);
	*xf = {
	    .reference = {.count = 1},
	    .destroy =
	        [](struct xrt_frame *xf) {
		        rs2_frame *f = reinterpret_cast<rs2_frame *>(xf->owner);

		        rs2_release_frame(f);
		        free(xf);
	        },
	    .owner = f.get(),
	    .width = static_cast<uint32_t>(vf.get_width()),
	    .height = static_cast<uint32_t>(vf.get_height()),
	    .stride = static_cast<uint32_t>(vf.get_stride_in_bytes()),
	    .size = static_cast<uint32_t>(f.get_data_size()),
	    .data = const_cast<uint8_t *>(reinterpret_cast<const uint8_t *>(f.get_data())),
	    .format = this->format,
	    .stereo_format = XRT_STEREO_FORMAT_NONE,
	    .timestamp = local_exposure_middle_timestamp_ns, // Tracking wants exposure middle timestamps.
	    .source_timestamp = static_cast<int64_t>(f.get_timestamp() * U_TIME_1MS_IN_NS),
	    .source_sequence = static_cast<uint64_t>(f.get_frame_number()),
	    .source_id = static_cast<uint64_t>(this->stream_index),
	};

	if (u_sink_debug_is_active(&this->debug_sink)) {
		u_sink_debug_push_frame(&this->debug_sink, xf);
	}

	{
		std::unique_lock<os::Mutex> lock(this->lock);
		if (this->running) {
			// Push the frame while we still hold a reference.
			xrt_sink_push_frame(this->target_sink, xf);
		}
	}

	// We're done with the frame now.
	xrt_frame_reference(&xf, nullptr);
}

xrt_result_t
FrameSource::cameraCalibration(t_camera_calibration *out_calibration)
{
	if (!this->profile) {
		U_LOG_E("The camera has no calibration until a mode is configured");
		return XRT_ERROR_NO_MODE_CONFIGURED;
	}

	const auto intrinsics = this->profile->get_intrinsics();

	t_camera_distortion_model model;
	switch (intrinsics.model) {
	case RS2_DISTORTION_NONE: model = T_DISTORTION_PINHOLE; break;
	case RS2_DISTORTION_KANNALA_BRANDT4: model = T_DISTORTION_FISHEYE_KB4; break;
	default:
		for (size_t i = 0; i < ARRAY_SIZE(intrinsics.coeffs); i++) {
			// NOTE: this may seem stupid, and it is. but sadly required
			if (intrinsics.coeffs[i] != 0.) {
				throw std::runtime_error("Got unsupported realsense distortion model " +
				                         std::string(rs2_distortion_to_string(intrinsics.model)));
			}
		}
		model = T_DISTORTION_PINHOLE;
	}

	t_camera_calibration calibration = {
	    .image_size_pixels = {intrinsics.width, intrinsics.height},
	    .intrinsics = {{0}},
	    .distortion_parameters_as_array = {0},
	    .distortion_model = model,
	};

	t_camera_calibration_fill_intrinsics( //
	    &calibration,                     //
	    intrinsics.fx,                    //
	    intrinsics.fy,                    //
	    intrinsics.ppx,                   //
	    intrinsics.ppy);                  //

	static_assert(ARRAY_SIZE(calibration.distortion_parameters_as_array) >= ARRAY_SIZE(intrinsics.coeffs));
	for (size_t i = 0; i < ARRAY_SIZE(intrinsics.coeffs); i++) {
		calibration.distortion_parameters_as_array[i] = intrinsics.coeffs[i];
	}

	*out_calibration = calibration;

	return XRT_SUCCESS;
}

xrt_pose
FrameSource::poseInDevice() const
{
	// Extrinsics don't depend on the mode, any profile of our stream will do.
	const auto &profiles = this->frame_sensor->available_profiles;
	const auto it = std::find_if(profiles.begin(), profiles.end(), [&](const rs2::stream_profile &profile) {
		return profile.stream_index() == this->stream_index;
	});
	assert(it != profiles.end());

	// Maps points from the camera's frame into the origin's.
	const rs2_extrinsics extrinsics = it->get_extrinsics_to(this->frame_sensor->device->origin_profile);

	// librealsense is column-major, we are row-major.
	xrt_matrix_3x3 rotation;
	math_matrix_3x3_transpose(reinterpret_cast<const xrt_matrix_3x3 *>(extrinsics.rotation), &rotation);

	xrt_pose pose;
	math_quat_from_matrix_3x3(&rotation, &pose.orientation);
	math_quat_normalize(&pose.orientation);
	pose.position = {extrinsics.translation[0], extrinsics.translation[1], extrinsics.translation[2]};

	// librealsense uses OpenCV's convention.
	math_pose_convert_from_opencv(&pose, &pose);

	return pose;
}

xrt_result_t
FrameSource::streamStart()
{
	// ref the sensor so that it knows to start streaming
	if (!this->frame_sensor->refSensor()) {
		U_LOG_E("Can't start streaming, no mode has been configured");
		return XRT_ERROR_NO_MODE_CONFIGURED;
	}

	std::unique_lock<os::Mutex> lock(this->lock);
	this->running = true;

	return XRT_SUCCESS;
}

xrt_result_t
FrameSource::streamStop()
{
	{
		std::unique_lock<os::Mutex> lock(this->lock);
		// Also called on teardown, where we may never have started.
		if (!this->running) {
			return XRT_SUCCESS;
		}
		this->running = false;
	}

	// unref the sensor so that it knows to stop streaming
	this->frame_sensor->unrefSensor();

	return XRT_SUCCESS;
}

bool
FrameSource::isRunning()
{
	std::unique_lock<os::Mutex> lock(this->lock);
	return this->running;
}

void
FrameSource::breakApart()
{
	streamStop();
}

/*
 *
 * Context implementations
 *
 */

//! Creates a sensor and its frame sources, returns null if we have no use for the sensor.
static std::shared_ptr<FrameSensor>
createFrameSensor(xrt_frame_context *xfctx, const std::shared_ptr<Device> &device, const rs2::sensor &sensor)
{
	// Skip sensors that don't support global time.
	if (!sensor.supports(RS2_OPTION_GLOBAL_TIME_ENABLED)) {
		U_LOG_W("Sensor does not support changing global time option, skipping.");
		return nullptr;
	}

	auto profiles = sensor.get_stream_profiles();

	// Only video stream profiles that are usable for constellation tracking
	profiles.erase(std::remove_if(profiles.begin(), profiles.end(), filterProfiles), profiles.end());

	// Skip sensors with no filtered profiles.
	if (profiles.empty()) {
		return nullptr;
	}

	std::stable_sort(profiles.begin(), profiles.end(), sortProfiles);

	std::shared_ptr<FrameSensor> frame_sensor = std::make_shared<FrameSensor>(xfctx, device, sensor);
	frame_sensor->available_profiles = profiles;

	/*!
	 * @todo: Our profile filtering will only work on devices where all streams of a sensor have
	 *        *some* compatible mode. This is the case for some Realsense units. However, for the
	 *        d435i, this isn't an issue. On some units no modes will be available.
	 */

	std::set<int> stream_indices;
	for (const auto &profile : profiles) {
		stream_indices.insert(profile.stream_index());
	}

	for (const int stream_index : stream_indices) {
		std::unique_ptr<FrameSource> data_source =
		    std::make_unique<FrameSource>(xfctx, frame_sensor, stream_index);

		frame_sensor->frame_sources.push_back(data_source.release());

		xrt_frame_context_add(xfctx, frame_sensor->frame_sources.back()->getFrameNode());
	}

	return frame_sensor;
}

//! Creates a device with all of its usable sensors, a sensor which throws is skipped.
static std::shared_ptr<Device>
createDevice(xrt_frame_context *xfctx, const rs2::context &context, const rs2::device &rs2_device)
{
	auto device = std::make_shared<Device>(context, rs2_device);

	for (const auto &sensor : rs2_device.query_sensors()) {
		try {
			if (auto frame_sensor = createFrameSensor(xfctx, device, sensor)) {
				device->sensors.push_back(std::move(frame_sensor));
			}
		} catch (const std::exception &e) {
			U_LOG_W("Skipping a sensor of %s %s: %s", device->name.c_str(), device->serial.c_str(),
			        e.what());
		}
	}

	return device;
}

Context::Context(xrt_frame_context *xfctx)
{
	rs2::context rs2_context{};

	for (const auto &rs2_device : rs2_context.query_devices()) {
		try {
			auto device = createDevice(xfctx, rs2_context, rs2_device);
			if (!device->sensors.empty()) {
				this->devices.push_back(std::move(device));
			}
		} catch (const std::exception &e) {
			U_LOG_W("Skipping a realsense device: %s", e.what());
		}
	}

	if (this->devices.empty()) {
		throw std::runtime_error("No applicable sensors found on any device.");
	}

	// Only once nothing can throw anymore, so no thread is left behind on failure.
	for (auto &device : this->devices) {
		if (!device->startClockProbe()) {
			U_LOG_W(
			    "Failed to start the clock probe thread of %s %s, timestamps will not be latency corrected",
			    device->name.c_str(), device->serial.c_str());
		}
	}

	xrt_frame_context_add(xfctx, this->getFrameNode());
}

std::shared_ptr<FrameSensor>
Context::getSensor(uint32_t device_idx, uint32_t sensor_idx) const
{
	if (device_idx >= this->devices.size()) {
		return nullptr;
	}

	const auto frame_sensors = this->devices[device_idx]->frameSensors();
	if (sensor_idx >= frame_sensors.size()) {
		return nullptr;
	}

	return frame_sensors[sensor_idx];
}

FrameSource *
Context::getFrameSource(uint32_t device_idx, uint32_t sensor_idx, uint32_t frame_source_idx) const
{
	const auto sensor = getSensor(device_idx, sensor_idx);
	if (!sensor || frame_source_idx >= sensor->frame_sources.size()) {
		return nullptr;
	}

	return sensor->frame_sources[frame_source_idx];
}

void
Context::breakApart()
{
	for (auto &device : this->devices) {
		device->close();
	}
}

} // namespace xrt::drivers::realsense

using namespace xrt::drivers::realsense;

xrt_result_t
rs_ds_context_create(xrt_frame_context *xfctx, struct rs_ds_context **out_context)
try {
	Context *context = createContext(xfctx);
	(*out_context) = reinterpret_cast<struct rs_ds_context *>(context);
	return XRT_SUCCESS;
}
U_CATCH_GUARDS_WITH_RETURN(XRT_ERROR_UNCAUGHT_EXCEPTION)

xrt_result_t
rs_ds_context_device_count(rs_ds_context *raw_context, uint32_t *out_count)
try {
	Context *context = reinterpret_cast<Context *>(raw_context);
	(*out_count) = static_cast<uint32_t>(context->devices.size());
	return XRT_SUCCESS;
}
U_CATCH_GUARDS_WITH_RETURN(XRT_ERROR_UNCAUGHT_EXCEPTION)

xrt_result_t
rs_ds_context_device_sensor_count(rs_ds_context *raw_context, uint32_t device_idx, uint32_t *out_count)
try {
	Context *context = reinterpret_cast<Context *>(raw_context);

	if (device_idx >= context->devices.size()) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}

	(*out_count) = static_cast<uint32_t>(context->devices[device_idx]->frameSensors().size());

	return XRT_SUCCESS;
}
U_CATCH_GUARDS_WITH_RETURN(XRT_ERROR_UNCAUGHT_EXCEPTION)

xrt_result_t
rs_ds_context_sensor_frame_source_count(rs_ds_context *raw_context,
                                        uint32_t device_idx,
                                        uint32_t sensor_idx,
                                        uint32_t *out_count)
try {
	Context *context = reinterpret_cast<Context *>(raw_context);

	const auto sensor = context->getSensor(device_idx, sensor_idx);
	if (!sensor) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}

	(*out_count) = static_cast<uint32_t>(sensor->frame_sources.size());

	return XRT_SUCCESS;
}
U_CATCH_GUARDS_WITH_RETURN(XRT_ERROR_UNCAUGHT_EXCEPTION)

xrt_result_t
rs_ds_context_sensor_get_timing_event_source(struct rs_ds_context *raw_context,
                                             uint32_t device_idx,
                                             uint32_t sensor_idx,
                                             struct t_timing_event_source **out_timing_event_source)
try {
	Context *context = reinterpret_cast<Context *>(raw_context);

	const auto sensor = context->getSensor(device_idx, sensor_idx);
	if (!sensor) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}

	(*out_timing_event_source) = sensor->timing_event_source;
	return XRT_SUCCESS;
}
U_CATCH_GUARDS_WITH_RETURN(XRT_ERROR_UNCAUGHT_EXCEPTION)

xrt_result_t
rs_ds_context_sensor_enumerate_frame_modes(struct rs_ds_context *raw_context,
                                           uint32_t device_idx,
                                           uint32_t sensor_idx,
                                           struct xrt_fs_mode **out_modes,
                                           uint32_t **out_framerates,
                                           uint32_t *out_count)
try {
	Context *context = reinterpret_cast<Context *>(raw_context);

	const auto sensor = context->getSensor(device_idx, sensor_idx);
	if (!sensor) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}

	const auto modes = sensor->modes();

	xrt_fs_mode *array = U_TYPED_ARRAY_CALLOC(xrt_fs_mode, modes.size());
	if (array == nullptr && !modes.empty()) {
		return XRT_ERROR_ALLOCATION;
	}
	std::copy(modes.begin(), modes.end(), array);

	if (out_framerates != nullptr) {
		uint32_t *framerates = U_TYPED_ARRAY_CALLOC(uint32_t, modes.size());
		if (framerates == nullptr && !modes.empty()) {
			free(array);
			return XRT_ERROR_ALLOCATION;
		}
		for (size_t i = 0; i < modes.size(); i++) {
			framerates[i] = sensor->framerate(modes[i]);
		}
		(*out_framerates) = framerates;
	}

	(*out_modes) = array;
	(*out_count) = static_cast<uint32_t>(modes.size());
	return XRT_SUCCESS;
}
U_CATCH_GUARDS_WITH_RETURN(XRT_ERROR_UNCAUGHT_EXCEPTION)

xrt_result_t
rs_ds_context_sensor_configure_frame_mode(struct rs_ds_context *raw_context,
                                          uint32_t device_idx,
                                          uint32_t sensor_idx,
                                          uint32_t mode_idx)
try {
	Context *context = reinterpret_cast<Context *>(raw_context);

	const auto sensor = context->getSensor(device_idx, sensor_idx);
	if (!sensor) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}

	const auto modes = sensor->modes();

	if (mode_idx >= modes.size() || !sensor->configureMode(modes[mode_idx])) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}

	return XRT_SUCCESS;
}
U_CATCH_GUARDS_WITH_RETURN(XRT_ERROR_UNCAUGHT_EXCEPTION)

xrt_result_t
rs_ds_context_sensor_get_frame_source(rs_ds_context *raw_context,
                                      uint32_t device_idx,
                                      uint32_t sensor_idx,
                                      uint32_t frame_source_idx,
                                      t_camera_calibration *out_calib,
                                      struct xrt_frame_source **out_xfsrc)
try {
	Context *context = reinterpret_cast<Context *>(raw_context);

	FrameSource *data_source = context->getFrameSource(device_idx, sensor_idx, frame_source_idx);
	if (data_source == nullptr) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}

	if (out_calib) {
		const xrt_result_t xret = data_source->cameraCalibration(out_calib);
		if (xret != XRT_SUCCESS) {
			return xret;
		}
	}

	(*out_xfsrc) = data_source->frame_source;

	return XRT_SUCCESS;
}
U_CATCH_GUARDS_WITH_RETURN(XRT_ERROR_UNCAUGHT_EXCEPTION)

xrt_result_t
rs_ds_context_sensor_frame_source_get_pose(struct rs_ds_context *raw_context,
                                           uint32_t device_idx,
                                           uint32_t sensor_idx,
                                           uint32_t frame_source_idx,
                                           struct xrt_pose *out_pose)
try {
	Context *context = reinterpret_cast<Context *>(raw_context);

	FrameSource *data_source = context->getFrameSource(device_idx, sensor_idx, frame_source_idx);
	if (data_source == nullptr) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}

	(*out_pose) = data_source->poseInDevice();

	return XRT_SUCCESS;
}
U_CATCH_GUARDS_WITH_RETURN(XRT_ERROR_UNCAUGHT_EXCEPTION)

xrt_result_t
rs_ds_context_sensor_frame_source_set_playing(struct rs_ds_context *raw_context,
                                              uint32_t device_idx,
                                              uint32_t sensor_idx,
                                              uint32_t frame_source_idx,
                                              bool playing)
try {
	Context *context = reinterpret_cast<Context *>(raw_context);

	FrameSource *data_source = context->getFrameSource(device_idx, sensor_idx, frame_source_idx);
	if (data_source == nullptr) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}

	if (playing) {
		// Starting twice would take a second sensor reference.
		if (data_source->isRunning()) {
			return XRT_SUCCESS;
		}
		return data_source->streamStart();
	}
	data_source->streamStop();

	return XRT_SUCCESS;
}
U_CATCH_GUARDS_WITH_RETURN(XRT_ERROR_UNCAUGHT_EXCEPTION)
