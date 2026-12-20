// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Opt-in torn adaptive depth-mesh reprojection with stencil opposite-eye recovery.
 * @ingroup aux_render
 */

#pragma once

#include "xrt/xrt_compositor.h"
#include "vk/vk_helpers.h"

#ifdef __cplusplus
extern "C" {
#endif

struct render_resources;
struct render_depth_mesh;

//! Per-eye input for a stereo depth-mesh reprojection pass.
struct render_depth_mesh_eye_input
{
	VkSampler color_sampler;
	VkImageView color_view;
	struct xrt_normalized_rect color_norm_rect;

	VkSampler depth_sampler;
	VkImageView depth_view;
	struct xrt_normalized_rect depth_norm_rect;
	struct xrt_layer_depth_data depth_data;
	VkExtent2D depth_extent;

	struct xrt_pose src_pose;
	struct xrt_fov src_fov;
	struct xrt_pose target_pose;
	struct xrt_fov target_fov;
	VkExtent2D target_extent;
};

//! Stereo input for `render_depth_mesh_run`.
struct render_depth_mesh_input
{
	struct render_depth_mesh_eye_input eyes[2];
	//! Application layer and predicted scanout times in the same monotonic domain. Zero if unavailable.
	int64_t source_display_ns;
	int64_t target_display_ns;
	//! Optional explicit ASW extrapolation scale (>0 overrides timestamp ratio on reused frames; 0 = auto).
	float extrapolate_scale;
};

//! Returns true if `XRT_COMPOSITOR_DEPTH_MESH=1` is enabled.
bool
render_depth_mesh_enabled(void);

//! Returns true if `XRT_COMPOSITOR_ASW_MOTION=1` is enabled.
bool
render_depth_mesh_asw_motion_enabled(void);

//! Destroys any lazily allocated depth-mesh resources owned by `r`.
void
render_depth_mesh_fini(struct render_resources *r);

/*!
 * Lazily runs torn adaptive depth-mesh ingest (cached per submitted frame) and
 * single-pass stencil-masked warp (primary -> opposite eye -> rotation fallback)
 * into two warped eye images in `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`.
 *
 * False requests ordinary distortion. Fresh frames may still record motion history.
 * Reasons include:
 * - `XRT_COMPOSITOR_DEPTH_MESH` and ASW are off,
 * - the submitted frame is fresh AND head translation is below the configured
 *   threshold (zero overhead on on-time frames), or
 * - resource allocation fails (caller safely falls back to rotation-only).
 */
bool
render_depth_mesh_run(struct render_resources *r,
                      VkCommandBuffer cmd,
                      const struct render_depth_mesh_input *in,
                      VkImageView out_views[2]);

//! Returns the internal warped eye image for readback in tests (or VK_NULL_HANDLE).
VkImage
render_depth_mesh_get_output_image(const struct render_resources *r, uint32_t eye);

//! Returns the internal warped eye image format (or VK_FORMAT_UNDEFINED).
VkFormat
render_depth_mesh_get_output_format(const struct render_resources *r);

#ifdef __cplusplus
}
#endif
