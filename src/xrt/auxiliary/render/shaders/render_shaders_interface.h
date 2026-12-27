// Copyright 2019-2023, Collabora, Ltd.
// Copyright 2025, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Shader loading interface.
 * @author Lubosz Sarnecki <lubosz.sarnecki@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup aux_render
 */

#pragma once

#include "vk/vk_helpers.h"


#ifdef __cplusplus
extern "C" {
#endif


/*!
 * Holds all shaders.
 */
struct render_shaders
{
	VkShaderModule blit_comp;
	VkShaderModule blit_ms_comp;
	VkShaderModule clear_comp;
	VkShaderModule camera_frag;
	VkShaderModule fullscreen_vert;
	VkShaderModule output_frag;
	VkShaderModule layer_comp;
	VkShaderModule distortion_comp;

	VkShaderModule mesh_vert;
	VkShaderModule mesh_frag;


	/*
	 * New layer renderer.
	 */

	VkShaderModule layer_cylinder_vert;
	VkShaderModule layer_cylinder_frag;

	VkShaderModule layer_equirect2_vert;
	VkShaderModule layer_equirect2_frag;

	VkShaderModule layer_projection_vert;
	VkShaderModule layer_projection_frag;

	VkShaderModule layer_quad_vert;
	VkShaderModule layer_quad_frag;

	VkShaderModule depth_mesh_ingest_comp;
	VkShaderModule depth_mesh_merge_comp;
	VkShaderModule depth_mesh_emit_comp;
	VkShaderModule depth_mesh_warp_vert;
	VkShaderModule depth_mesh_warp_frag;
	VkShaderModule depth_mesh_rotation_frag;
	VkShaderModule depth_mesh_fill_down_comp;
	VkShaderModule depth_mesh_fill_up_frag;
	VkShaderModule depth_mesh_motion_luma_frag;
	VkShaderModule depth_mesh_motion_pyramid_comp;
	VkShaderModule depth_mesh_motion_camera_comp;
	VkShaderModule depth_mesh_motion_flow_comp;
	VkShaderModule depth_mesh_motion_filter_comp;
	VkShaderModule depth_mesh_asw_color_frag;
};

/*!
 * Loads all of the shaders that the compositor uses.
 */
bool
render_shaders_load(struct render_shaders *s, struct vk_bundle *vk);

/*!
 * Unload and cleanup shaders.
 */
void
render_shaders_fini(struct render_shaders *s, struct vk_bundle *vk);


#ifdef __cplusplus
}
#endif
