// Copyright 2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Base IMU source.
 * @author Jakob Bornecrantz <tbornecrantz@nvidia.com>
 * @ingroup base
 */

#include "util/u_misc.h"

#include "os/os_threading.h"

#include "b_imu_source.h"


#define B_IMU_SOURCE_MAX_SINKS 4

struct b_imu_source
{
	struct xrt_imu_source source;
	struct xrt_imu_sink sink;
	struct xrt_frame_node node;

	struct os_mutex mutex;

	bool running;

	struct xrt_imu_sink *sinks[B_IMU_SOURCE_MAX_SINKS];
};


/*
 *
 * xrt_imu_source functions.
 *
 */

static struct b_imu_source *
from_source(struct xrt_imu_source *xisrc)
{
	return container_of(xisrc, struct b_imu_source, source);
}

static xrt_result_t
b_imu_source_add_sink(struct xrt_imu_source *xisrc, struct xrt_imu_sink *xs)
{
	struct b_imu_source *bis = from_source(xisrc);
	xrt_result_t xret = XRT_ERROR_ALLOCATION;

	os_mutex_lock(&bis->mutex);
	for (size_t i = 0; i < ARRAY_SIZE(bis->sinks); i++) {
		if (bis->sinks[i] == NULL) {
			bis->sinks[i] = xs;
			xret = XRT_SUCCESS;
			break;
		}
	}
	os_mutex_unlock(&bis->mutex);

	return xret;
}

static void
b_imu_source_remove_sink(struct xrt_imu_source *xisrc, struct xrt_imu_sink *xs)
{
	struct b_imu_source *bis = from_source(xisrc);

	os_mutex_lock(&bis->mutex);
	for (size_t i = 0; i < ARRAY_SIZE(bis->sinks); i++) {
		if (bis->sinks[i] == xs) {
			bis->sinks[i] = NULL;
		}
	}
	os_mutex_unlock(&bis->mutex);
}


/*
 *
 * xrt_imu_sink functions.
 *
 */

static struct b_imu_source *
from_sink(struct xrt_imu_sink *xs)
{
	return container_of(xs, struct b_imu_source, sink);
}

/*!
 * The lock is held while pushing, sinks are not reference counted so this is
 * what stops remove_sink from returning while a push to the sink is in flight.
 */
static void
b_imu_source_push_imu(struct xrt_imu_sink *xs, struct xrt_imu_sample *sample)
{
	struct b_imu_source *bis = from_sink(xs);

	os_mutex_lock(&bis->mutex);
	if (bis->running) {
		for (size_t i = 0; i < ARRAY_SIZE(bis->sinks); i++) {
			if (bis->sinks[i] != NULL) {
				xrt_sink_push_imu(bis->sinks[i], sample);
			}
		}
	}
	os_mutex_unlock(&bis->mutex);
}


/*
 *
 * xrt_frame_node functions.
 *
 */

static struct b_imu_source *
from_node(struct xrt_frame_node *node)
{
	return container_of(node, struct b_imu_source, node);
}

static void
b_imu_source_break_apart(struct xrt_frame_node *node)
{
	struct b_imu_source *bis = from_node(node);

	os_mutex_lock(&bis->mutex);
	bis->running = false;
	os_mutex_unlock(&bis->mutex);
}

static void
b_imu_source_destroy(struct xrt_frame_node *node)
{
	struct b_imu_source *bis = from_node(node);

	os_mutex_destroy(&bis->mutex);

	free(bis);
}


/*
 *
 * 'Exported' functions.
 *
 */

xrt_result_t
b_imu_source_create(struct xrt_frame_context *xfctx, struct xrt_imu_sink **out_sink, struct xrt_imu_source **out_source)
{
	struct b_imu_source *bis = U_TYPED_CALLOC(struct b_imu_source);
	if (bis == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	if (os_mutex_init(&bis->mutex) != 0) {
		free(bis);
		return XRT_ERROR_SYNC_PRIMITIVE_CREATION_FAILED;
	}

	bis->source.add_sink = b_imu_source_add_sink;
	bis->source.remove_sink = b_imu_source_remove_sink;
	bis->sink.push_imu = b_imu_source_push_imu;
	bis->node.break_apart = b_imu_source_break_apart;
	bis->node.destroy = b_imu_source_destroy;
	bis->running = true;

	xrt_frame_context_add(xfctx, &bis->node);

	*out_sink = &bis->sink;
	*out_source = &bis->source;

	return XRT_SUCCESS;
}
