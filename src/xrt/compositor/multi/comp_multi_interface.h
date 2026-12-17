// Copyright 2021, Collabora, Ltd.
// Copyright 2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Interface for the multi-client layer code.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup comp_main
 */

#pragma once

#include "xrt/xrt_compositor.h"


#ifdef __cplusplus
extern "C" {
#endif

struct u_pacing_app_factory;
struct xrt_system_context;

/*!
 * Optional observer owned by the caller. Both callbacks must be provided.
 * Called synchronously on begin/end and destruction, respectively. Destruction
 * also means the session has stopped, even if end was never called.
 * Registration and context release must be serialized with these operations.
 * Clear the observer before releasing its context.
 */
struct comp_multi_lifecycle_callbacks
{
	void (*set_active)(void *ctx, bool active);
	void (*destroyed)(void *ctx);
	xrt_result_t (*get_reference_bounds)(void *ctx, enum xrt_reference_space_type type, struct xrt_vec2 *bounds);
};

//! Only accepts a native compositor created by comp_multi.
void
comp_multi_compositor_set_lifecycle_callbacks(struct xrt_compositor_native *xcn,
                                              const struct comp_multi_lifecycle_callbacks *callbacks,
                                              void *ctx);



typedef xrt_result_t (*comp_multi_view_config_callback_func_t)(struct xrt_compositor_native *xcn,
                                                               enum xrt_view_type view_type,
                                                               struct xrt_view_config *out_view_config);

/*!
 * Create a "system compositor" that can handle multiple clients (each
 * through a "multi compositor") and that drives a single native compositor.
 *
 * Ownership of @p xcn and @p upaf transfers to the system compositor only on
 * @ref XRT_SUCCESS (on failure the caller remains responsible for destroying
 * them). The created @p out_xsysc is registered with and owned by @p xsctx.
 *
 * @param xsctx         System context that owns the created system compositor.
 * @param xcn           Native compositor that clients are multiplexed to.
 * @param upaf          App pacing factory, one pacer created per client.
 * @param xsci          Information to be exposed.
 * @param do_warm_start Should we always submit a frame at startup.
 * @param out_xsysc     Created @ref xrt_system_compositor, owned by @p xsctx.
 *
 * @public @memberof multi_system_compositor
 */
xrt_result_t
comp_multi_create_system_compositor(struct xrt_system_context *xsctx,
                                    struct xrt_compositor_native *xcn,
                                    struct u_pacing_app_factory *upaf,
                                    comp_multi_view_config_callback_func_t get_view_config_callback,
                                    const struct xrt_system_compositor_info *xsci,
                                    bool do_warm_start,
                                    struct xrt_system_compositor **out_xsysc);


#ifdef __cplusplus
}
#endif
