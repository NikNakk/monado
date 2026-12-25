// Copyright 2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  IMU source interface, IMU sinks can be added and removed at runtime.
 * @author Jakob Bornecrantz <tbornecrantz@nvidia.com>
 * @ingroup xrt_iface
 */

#pragma once

#include "xrt/xrt_results.h"
#include "xrt/xrt_tracking.h"

#ifdef __cplusplus
extern "C" {
#endif


/*!
 * @interface xrt_imu_source
 *
 * Something that produces IMU samples, and pushes them to all sinks added to
 * it. The IMU counterpart of @ref xrt_frame_source and
 * @ref t_timing_event_source.
 *
 * Implementations **must** also implement @ref xrt_frame_node. Once
 * @ref xrt_imu_source::remove_sink returns the sink will not be pushed to
 * again, so it is safe to destroy it.
 *
 * The same sample is pushed to all sinks, so they must not modify it. Sinks
 * must not add or remove sinks on the same source from within
 * @ref xrt_imu_sink::push_imu.
 *
 * @ingroup xrt_iface
 */
struct xrt_imu_source
{
	/*!
	 * Add a sink that IMU samples will be pushed to.
	 *
	 * @param xisrc The IMU source.
	 * @param xs    The sink to add.
	 *
	 * @return XRT_SUCCESS, XRT_ERROR_ALLOCATION if the source is full, or
	 *         another error if the source can't take sinks right now.
	 */
	xrt_result_t (*add_sink)(struct xrt_imu_source *xisrc, struct xrt_imu_sink *xs);

	/*!
	 * Remove a sink, does nothing if it hasn't been added. Waits for any
	 * in-flight push to the sink to return.
	 *
	 * @param xisrc The IMU source.
	 * @param xs    The sink to remove.
	 */
	void (*remove_sink)(struct xrt_imu_source *xisrc, struct xrt_imu_sink *xs);
};

/*!
 * @copydoc xrt_imu_source::add_sink
 *
 * Helper for calling through the function pointer.
 *
 * @public @memberof xrt_imu_source
 */
XRT_NONNULL_ALL static inline xrt_result_t
xrt_imu_source_add_sink(struct xrt_imu_source *xisrc, struct xrt_imu_sink *xs)
{
	return xisrc->add_sink(xisrc, xs);
}

/*!
 * @copydoc xrt_imu_source::remove_sink
 *
 * Helper for calling through the function pointer.
 *
 * @public @memberof xrt_imu_source
 */
XRT_NONNULL_ALL static inline void
xrt_imu_source_remove_sink(struct xrt_imu_source *xisrc, struct xrt_imu_sink *xs)
{
	xisrc->remove_sink(xisrc, xs);
}


#ifdef __cplusplus
}
#endif
