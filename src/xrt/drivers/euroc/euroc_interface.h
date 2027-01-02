// Copyright 2021, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Interface for @ref drv_euroc
 * @author Mateo de Mayo <mateo.demayo@collabora.com>
 * @ingroup drv_euroc
 */

#pragma once

#include "xrt/xrt_frameserver.h"
#include "xrt/xrt_tracking.h"

#include "util/u_logging.h"
#include "util/u_time.h"

#include "tracking/t_tracking.h"
#include "tracking/t_constellation.h"


#ifdef __cplusplus
extern "C" {
#endif

/*!
 * @defgroup drv_euroc Euroc driver
 * @ingroup drv
 *
 * @brief Provide euroc dataset playback features for SLAM evaluation
 *
 * This driver works with any dataset using the EuRoC format.
 * Original EuRoC datasets and more information about them can be found in
 * https://projects.asl.ethz.ch/datasets/doku.php?id=kmavvisualinertialdatasets
 */

/*!
 * Playback configuration for the euroc player.
 *
 * @ingroup drv_euroc
 */
struct euroc_player_playback_config
{
	uint32_t cam_count;       //!< Number of cameras to stream from the dataset
	uint32_t imu_count;       //!< Number of IMUs to stream from the dataset
	bool color;               //!< If RGB available but this is false, images will be loaded in grayscale
	bool gt;                  //!< Whether to send groundtruth data (if available) to the SLAM tracker
	bool skip_perc;           //!< Whether @ref skip_first represents percentage or seconds
	float skip_first;         //!< How much of the first dataset samples to skip, @see skip_perc
	float play_for;           //!< Seconds to play after the skip, 0 plays to the end
	float scale;              //!< Scale of each frame; e.g., 0.5 (half), 1.0 (avoids resize)
	bool max_speed;           //!< If true, push samples as fast as possible, other wise @see speed
	double speed;             //!< Intended reproduction speed if @ref max_speed is false
	bool send_all_imus_first; //!< If enabled all imu samples will be sent before img samples
	bool paused;              //!< Whether to pause the playback
	bool play_from_start;     //!< If set, the euroc player does not wait for user input to start
	bool print_progress;      //!< Whether to print progress to stdout (useful for CLI runs)
	//! Delay camera frame delivery by this many ns, without changing their timestamps
	time_duration_ns cam_delay_ns;
	//! Delay IMU sample delivery by this many ns, without changing their timestamps
	time_duration_ns imu_delay_ns;
};

struct euroc_player_dataset_camera
{
	bool calib_valid;
	struct t_camera_calibration calib;
	struct xrt_pose pose;
};

struct euroc_player_dataset_imu
{
	bool has_led_model;
	struct t_constellation_tracker_led led_storage[XRT_CONSTELLATION_MAX_LEDS_PER_DEVICE];
	//! The `leds` field is always null so this struct can be freely copied, use
	//! @ref euroc_player_dataset_imu_get_led_model to get a usable model.
	struct t_constellation_tracker_led_model led_model;

	//! Whether the dataset recorded the IMU calibration in the IMU sensor.json.
	bool has_imu_calibration;
	struct xrt_imu_noise_calibration imu_calibration;
};

/*!
 * Describes information about a particular EuRoC dataset residing in `path`.
 *
 * @ingroup drv_euroc
 */
struct euroc_player_dataset_info
{
	char path[256];

	uint32_t cam_count;
	struct euroc_player_dataset_camera cams[XRT_TRACKING_MAX_FRAME_SOURCES];

	uint32_t imu_count;
	struct euroc_player_dataset_imu imus[XRT_TRACKING_MAX_IMUS];

	bool is_colored;
	//! Whether this dataset has groundtruth data available
	bool has_gt;
	const char *gt_device_name;
	//! The width for the camera frames
	uint32_t width;
	//! The height for the camera frames
	uint32_t height;
};

/*!
 * Configuration for the euroc player.
 *
 * @ingroup drv_euroc
 */
struct euroc_player_config
{
	enum u_logging_level log_level;
	struct euroc_player_dataset_info dataset;
	struct euroc_player_playback_config playback;
};

/*!
 * Fills in an @ref euroc_player_config with defaults based on the provided dataset path.
 *
 * @ingroup drv_euroc
 */
void
euroc_player_fill_default_config_for(struct euroc_player_config *config, const char *path);

/*!
 * Create an euroc player from a path to a dataset.
 *
 * @ingroup drv_euroc
 */
struct xrt_fs *
euroc_player_create(struct xrt_frame_context *xfctx, const char *path, struct euroc_player_config *config);

/*!
 * Gets the dataset info for a EuRoC player.
 */
void
euroc_player_get_dataset_info(struct xrt_fs *xfs, const struct euroc_player_dataset_info **out_dataset_info);

/*!
 * Gets the LED model of a dataset IMU, with `leds` pointing into @p imu.
 *
 * @param imu                The IMU to get the model of, must outlive any use of the returned model's LEDs.
 * @param[out] out_led_model The LED model, only written to on success. The LEDs must not be modified,
 *                           and `compute_led_visibility` is null as datasets don't record it.
 *
 * @return Whether the IMU has a LED model.
 *
 * @ingroup drv_euroc
 */
bool
euroc_player_dataset_imu_get_led_model(const struct euroc_player_dataset_imu *imu,
                                       struct t_constellation_tracker_led_model *out_led_model);

/*!
 * Create a auto prober for the fake euroc device.
 *
 * @ingroup drv_euroc
 */
struct xrt_auto_prober *
euroc_create_auto_prober(void);

/*!
 * Tracks an euroc dataset with the SLAM tracker.
 *
 * @param should_exit External exit condition, the run will end if it becomes true
 * @param euroc_path Dataset path
 * @param slam_config Path to config file for the SLAM system
 * @param output_path Path to write resulting tracking data to
 *
 * @ingroup drv_euroc
 */
void
euroc_run_dataset(const char *euroc_path,
                  const char *slam_config,
                  const char *output_path,
                  const volatile bool *should_exit);

/*!
 * @dir drivers/euroc
 *
 * @brief @ref drv_euroc files.
 */

#ifdef __cplusplus
}
#endif
