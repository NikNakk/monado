// Copyright 2020, Collabora, Ltd.
// Copyright 2026, Beyley Cardellio
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Interface to RealSense devices.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Beyley Cardellio <ep1cm1n10n123@gmail.com>
 * @ingroup drv_realsense
 */

#pragma once

#include "xrt/xrt_config_have.h"
#include "xrt/xrt_frame_source.h"
#include "xrt/xrt_frameserver.h"

#include "tracking/t_tracking.h"
#include "tracking/t_time_sync.h"


#ifdef __cplusplus
extern "C" {
#endif

struct xrt_frame_context;

struct rs_ds_context;

/*!
 * @defgroup drv_realsense Intel RealSense driver
 * @ingroup drv
 *
 * @brief Driver for the Intel Realsense devices.
 */

#define REALSENSE_MOVIDIUS_VID 0x03E7
#define REALSENSE_MOVIDIUS_PID 0x2150

#define REALSENSE_TM2_VID 0x8087
#define REALSENSE_TM2_PID 0x0B37

#define RS_TRACKING_DISABLED -1
#define RS_TRACKING_UNSPECIFIED 0
#define RS_TRACKING_DEVICE_SLAM 1
#define RS_TRACKING_HOST_SLAM 2

/*!
 * Create a auto prober for rs devices.
 *
 * @ingroup drv_realsense
 */
struct xrt_auto_prober *
rs_create_auto_prober(void);

/*!
 * Creates a RealSense SLAM source from the appropriate @p device_idx.
 * The streaming configuration is loaded from the global config file.
 *
 * @param xfctx Frame context this frameserver lifetime is tied to.
 * @param device_idx Index of the realsense device to use. Usually 0 if you only
 * have one RealSense device.
 * @return Frameserver with SLAM streaming capabilities.
 */
struct xrt_fs *
rs_source_create(struct xrt_frame_context *xfctx, int device_idx);

/*!
 * Creates an xrt_device that exposes the onboard tracking of a Realsense device
 * (ie. probably a T265)
 * @return An xrt_device that you can call get_tracked_pose on with XRT_INPUT_GENERIC_TRACKER_POSE
 */
struct xrt_device *
rs_create_tracked_device_internal_slam(void);


#ifdef XRT_HAVE_REALSENSE_MODERN

/*
 *
 * Generic data source
 *
 */

/*!
 * Creates a data source context for enumerating and creating realsense data sources.
 */
xrt_result_t
rs_ds_context_create(struct xrt_frame_context *xfctx, struct rs_ds_context **out_context);

/*!
 * Gets the amount of devices present in the data source context.
 */
xrt_result_t
rs_ds_context_device_count(struct rs_ds_context *context, uint32_t *out_count);

/*!
 * Gets the amount of sensors present in the device.
 */
xrt_result_t
rs_ds_context_device_sensor_count(struct rs_ds_context *context, uint32_t device_idx, uint32_t *out_count);

/*!
 * Gets the amount of data sources present in the sensor.
 */
xrt_result_t
rs_ds_context_sensor_frame_source_count(struct rs_ds_context *context,
                                        uint32_t device_idx,
                                        uint32_t sensor_idx,
                                        uint32_t *out_count);

/*!
 * Gets the timing event source for this particular sensor.
 *
 * It is not guaranteed timing events will be emit when no data sources are playing.
 *
 * @param[in]  context                 The data source context
 * @param[in]  device_idx              The index into the device array
 * @param[in]  sensor_idx              The index into the device's sensor array
 * @param[out] out_timing_event_source The sensor's timing event source
 */
xrt_result_t
rs_ds_context_sensor_get_timing_event_source(struct rs_ds_context *context,
                                             uint32_t device_idx,
                                             uint32_t sensor_idx,
                                             struct t_timing_event_source **out_timing_event_source);

/*!
 * Enumerates the modes all of a sensor's data sources support.
 *
 * Returns modes in descending order of resolution, so selecting
 * mode 0 will provide the highest resolution image.
 *
 * The framerate isn't part of a mode, the highest one available for a mode is used
 * and reported in @p out_framerates.
 *
 * @param[in]  context    The data source context
 * @param[in]  device_idx The index into the device array
 * @param[in]  sensor_idx The index into the device's sensor array
 * @param[out] out_modes  Array of modes, must be freed by the caller with free()
 * @param[out] out_framerates Framerate of each mode, freed like @p out_modes (optional)
 * @param[out] out_count  The number of modes
 */
xrt_result_t
rs_ds_context_sensor_enumerate_frame_modes(struct rs_ds_context *context,
                                           uint32_t device_idx,
                                           uint32_t sensor_idx,
                                           struct xrt_fs_mode **out_modes,
                                           uint32_t **out_framerates,
                                           uint32_t *out_count);

/*!
 * Sets the mode of all of a sensor's data sources, none of which may be playing.
 *
 * There is no default mode, this must be called before playing or getting calibrations.
 *
 * The camera calibration depends on the mode, so get it after calling this.
 *
 * @param[in] context    The data source context
 * @param[in] device_idx The index into the device array
 * @param[in] sensor_idx The index into the device's sensor array
 * @param[in] mode_idx   The index into the modes from @ref rs_ds_context_sensor_enumerate_frame_modes
 */
xrt_result_t
rs_ds_context_sensor_configure_frame_mode(struct rs_ds_context *context,
                                          uint32_t device_idx,
                                          uint32_t sensor_idx,
                                          uint32_t mode_idx);

/*!
 * Gets the data source, and optionally the camera calibration, of a sensor's data source.
 *
 * @param[in]  context                 The data source context
 * @param[in]  device_idx              The index into the device array
 * @param[in]  sensor_idx              The index into the device's sensor array
 * @param[in]  frame_source_idx        The index into the sensor's data source array
 * @param[out] out_calib               The camera calibration (optional)
 * @param[out] out_xfsrc               A pointer to store the frame source
 */
xrt_result_t
rs_ds_context_sensor_get_frame_source(struct rs_ds_context *context,
                                      uint32_t device_idx,
                                      uint32_t sensor_idx,
                                      uint32_t frame_source_idx,
                                      struct t_camera_calibration *out_calib,
                                      struct xrt_frame_source **out_xfsrc);

/*!
 * Gets the pose of a frame source's camera relative to its device.
 *
 * The device's origin is its IMU, or its first IR camera if it has no IMU. Both the device and camera
 * frames use OpenXR's convention (+x right, +y up, -z forward), not OpenCV's.
 *
 * @param[in]  context          The data source context
 * @param[in]  device_idx       The index into the device array
 * @param[in]  sensor_idx       The index into the device's sensor array
 * @param[in]  frame_source_idx The index into the sensor's data source array
 * @param[out] out_pose         The camera's pose in the device frame
 */
xrt_result_t
rs_ds_context_sensor_frame_source_get_pose(struct rs_ds_context *context,
                                           uint32_t device_idx,
                                           uint32_t sensor_idx,
                                           uint32_t frame_source_idx,
                                           struct xrt_pose *out_pose);

/*!
 * Sets whether the frame source is playing or not.
 *
 * @param[in] context          The data source context
 * @param[in] device_idx       The index into the device array
 * @param[in] sensor_idx       The index into the device's sensor array
 * @param[in] frame_source_idx The index into the sensor's data source array
 * @param[in] playing          Whether the frame source should be playing
 */
xrt_result_t
rs_ds_context_sensor_frame_source_set_playing(
    struct rs_ds_context *context, uint32_t device_idx, uint32_t sensor_idx, uint32_t frame_source_idx, bool playing);

#endif /* XRT_HAVE_REALSENSE_MODERN */

/*!
 * @dir drivers/realsense
 *
 * @brief @ref drv_realsense files.
 */


#ifdef __cplusplus
}
#endif
