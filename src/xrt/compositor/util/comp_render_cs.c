// Copyright 2019-2024, Collabora, Ltd.
// Copyright 2025-2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Compositor (compute shader) rendering code.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Christoph Haag <christoph.haag@collabora.com>
 * @author Fernando Velazquez Innella <finnella@magicleap.com>
 * @author Rylie Pavlik <rylie.pavlik@collabora.com>
 * @ingroup comp_util
 */

#include "util/comp_layer_accum.h"
#include "xrt/xrt_compositor.h"

#include "os/os_time.h"

#include "math/m_api.h"
#include "math/m_mathinclude.h"

#include "render/render_quad_bounds.h"
#include "render/render_layer_specialization.h"

#include "util/u_misc.h"
#include "util/u_trace_marker.h"

#include "vk/vk_helpers.h"
#include "vk/vk_compositor_flags.h"

#include "render/render_depth_mesh.h"
#include "render/render_interface.h"

#include "layer_defines.inc.glsl"

#include "util/comp_render.h"
#include "util/comp_render_helpers.h"
#include "util/comp_base.h"


/*
 *
 * Helpers
 *
 */

static inline const struct comp_swapchain_image *
get_layer_image(const struct comp_layer *layer, uint32_t swapchain_index, uint32_t image_index)
{

	const struct comp_swapchain *sc = (struct comp_swapchain *)(comp_layer_get_swapchain(layer, swapchain_index));
	return &sc->images[image_index];
}

static inline const struct comp_swapchain_image *
get_layer_depth_image(const struct comp_layer *layer, uint32_t swapchain_index, uint32_t image_index)
{

	const struct comp_swapchain *sc =
	    (struct comp_swapchain *)(comp_layer_get_depth_swapchain(layer, swapchain_index));
	return &sc->images[image_index];
}

#ifdef XRT_OS_OSX
static void
cmd_sample_projection_source_image(struct render_compute *render,
                                   const struct comp_layer *layer,
                                   uint32_t swapchain_index,
                                   uint32_t image_index,
                                   uint32_t array_index)
{
	struct render_resources *r = render->r;
	if (swapchain_index >= r->view_count) {
		return;
	}

	struct render_buffer *buffer = &r->apple_source_debug.buffers[swapchain_index];
	if (buffer->buffer == VK_NULL_HANDLE) {
		return;
	}

	struct vk_bundle *vk = r->vk;
	struct comp_swapchain *sc = (struct comp_swapchain *)comp_layer_get_swapchain(layer, swapchain_index);
	// Debug copies require transfer-source usage and a known four-byte format.
	if (!render_debug_sample_format_supported((VkFormat)sc->vkic.info.format) ||
	    (sc->vkic.info.bits & XRT_SWAPCHAIN_USAGE_TRANSFER_SRC) == 0 || sc->vkic.info.sample_count != 1) {
		return;
	}
	const uint32_t base_array_layer = array_index * sc->vkic.info.face_count;
	const VkImage image = sc->vkic.images[image_index].handle;
	const VkImageSubresourceRange subresource_range = {
	    .aspectMask = vk_csci_get_barrier_aspect_mask(sc->vkic.info.format),
	    .baseMipLevel = 0,
	    .levelCount = 1,
	    .baseArrayLayer = base_array_layer,
	    .layerCount = sc->vkic.info.face_count,
	};
	const VkBufferMemoryBarrier buffer_barrier = {
	    .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .buffer = buffer->buffer,
	    .offset = 0,
	    .size = VK_WHOLE_SIZE,
	};
	const int32_t center_x = (int32_t)(sc->vkic.info.width / 2);
	const int32_t center_y = (int32_t)(sc->vkic.info.height / 2);
	const VkBufferImageCopy copies[2] = {
	    {
	        .bufferOffset = 0,
	        .imageSubresource =
	            {
	                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	                .mipLevel = 0,
	                .baseArrayLayer = base_array_layer,
	                .layerCount = 1,
	            },
	        .imageExtent =
	            {
	                .width = 1,
	                .height = 1,
	                .depth = 1,
	            },
	    },
	    {
	        .bufferOffset = 4,
	        .imageSubresource =
	            {
	                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	                .mipLevel = 0,
	                .baseArrayLayer = base_array_layer,
	                .layerCount = 1,
	            },
	        .imageOffset =
	            {
	                .x = center_x,
	                .y = center_y,
	                .z = 0,
	            },
	        .imageExtent =
	            {
	                .width = 1,
	                .height = 1,
	                .depth = 1,
	            },
	    },
	};

	vk_cmd_image_barrier_gpu_locked(              //
	    vk,                                       //
	    r->cmd,                                   //
	    image,                                    //
	    0,                                        //
	    VK_ACCESS_TRANSFER_READ_BIT,              //
	    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, //
	    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,     //
	    subresource_range);                       //

	vk->vkCmdCopyImageToBuffer( //
	    r->cmd,                 //
	    image,                  //
	    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer->buffer, ARRAY_SIZE(copies), copies);

	vk->vkCmdPipelineBarrier( //
	    r->cmd,               //
	    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &buffer_barrier, 0, NULL);

	vk_cmd_image_barrier_gpu_locked(              //
	    vk,                                       //
	    r->cmd,                                   //
	    image,                                    //
	    VK_ACCESS_TRANSFER_READ_BIT,              //
	    VK_ACCESS_SHADER_READ_BIT,                //
	    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,     //
	    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, //
	    subresource_range);                       //

	r->apple_source_debug.formats[swapchain_index] = (VkFormat)sc->vkic.info.format;
	r->apple_source_debug.image_indices[swapchain_index] = image_index;
	r->apple_source_debug.active_view_mask |= (1u << swapchain_index);
	r->apple_source_debug.pending = true;
}
#endif


static inline uint32_t
xrt_layer_to_cs_layer_type(const struct xrt_layer_data *data)
{
	switch (data->type) {
	case XRT_LAYER_QUAD: return LAYER_COMP_TYPE_QUAD;
	case XRT_LAYER_CYLINDER: return LAYER_COMP_TYPE_CYLINDER;
	case XRT_LAYER_EQUIRECT2: return LAYER_COMP_TYPE_EQUIRECT2;
	case XRT_LAYER_PROJECTION:
	case XRT_LAYER_PROJECTION_DEPTH:
		if ((data->flags & XRT_LAYER_SPLIT_QUAD_VIEW_CONTEXT) != 0) {
			return LAYER_COMP_TYPE_CONTEXT;
		} else if ((data->flags & XRT_LAYER_SPLIT_QUAD_VIEW_INSET) != 0) {
			return LAYER_COMP_TYPE_INSET;
		} else {
			return LAYER_COMP_TYPE_PROJECTION;
		}
	default: U_LOG_E("Invalid layer type! %u", data->type); return LAYER_COMP_TYPE_NOOP;
	}
}


/*
 *
 * Compute layer data builders.
 *
 */

/// Data setup for a cylinder layer
static inline void
do_cs_cylinder_layer(const struct comp_layer *layer,
                     const struct xrt_matrix_4x4 *eye_view_mat,
                     const struct xrt_matrix_4x4 *world_view_mat,
                     uint32_t view_index,
                     uint32_t cur_layer,
                     uint32_t cur_image,
                     VkSampler clamp_to_edge,
                     VkSampler clamp_to_border_black,
                     VkSampler src_samplers[RENDER_MAX_IMAGES_SIZE],
                     VkImageView src_image_views[RENDER_MAX_IMAGES_SIZE],
                     struct render_compute_layer_ubo_data *ubo_data,
                     uint32_t *out_cur_image)
{
	const struct xrt_layer_data *layer_data = &layer->data;
	const struct xrt_layer_cylinder_data *c = &layer_data->cylinder;
	const uint32_t array_index = c->sub.array_index;
	const struct comp_swapchain_image *image = get_layer_image(layer, 0, c->sub.image_index);

	// Image to use.
	src_samplers[cur_image] = clamp_to_edge;
	src_image_views[cur_image] = get_image_view(image, layer_data->flags, array_index);

	// Used for Subimage and OpenGL flip.
	set_post_transform_rect(                           //
	    layer_data,                                    // data
	    &c->sub.norm_rect,                             // src_norm_rect
	    false,                                         // invert_flip
	    &ubo_data->layers[cur_layer].post_transforms); // out_norm_rect

	ubo_data->layers[cur_layer].cylinder_data.central_angle = c->central_angle;
	ubo_data->layers[cur_layer].cylinder_data.aspect_ratio = c->aspect_ratio;

	struct xrt_vec3 scale = {1.f, 1.f, 1.f};

	struct xrt_matrix_4x4 model;
	math_matrix_4x4_model(&c->pose, &scale, &model);

	struct xrt_matrix_4x4 model_inv;
	math_matrix_4x4_inverse(&model, &model_inv);

	const struct xrt_matrix_4x4 *v = is_layer_view_space(layer_data) ? eye_view_mat : world_view_mat;

	struct xrt_matrix_4x4 v_inv;
	math_matrix_4x4_inverse(v, &v_inv);

	math_matrix_4x4_multiply(&model_inv, &v_inv, &ubo_data->layers[cur_layer].mv_inverse);

	// Simplifies the shader.
	if (c->radius >= INFINITY) {
		ubo_data->layers[cur_layer].cylinder_data.radius = 0.f;
	} else {
		ubo_data->layers[cur_layer].cylinder_data.radius = c->radius;
	}

	ubo_data->layers[cur_layer].cylinder_data.central_angle = c->central_angle;
	ubo_data->layers[cur_layer].cylinder_data.aspect_ratio = c->aspect_ratio;

	ubo_data->layers[cur_layer].image_info.color_image_index = cur_image;
	cur_image++;

	*out_cur_image = cur_image;
}

/// Data setup for an "equirect2" layer
static inline void
do_cs_equirect2_layer(const struct comp_layer *layer,
                      const struct xrt_matrix_4x4 *eye_view_mat,
                      const struct xrt_matrix_4x4 *world_view_mat,
                      uint32_t view_index,
                      uint32_t cur_layer,
                      uint32_t cur_image,
                      VkSampler clamp_to_edge,
                      VkSampler clamp_to_border_black,
                      VkSampler src_samplers[RENDER_MAX_IMAGES_SIZE],
                      VkImageView src_image_views[RENDER_MAX_IMAGES_SIZE],
                      struct render_compute_layer_ubo_data *ubo_data,
                      uint32_t *out_cur_image)
{
	const struct xrt_layer_data *layer_data = &layer->data;
	const struct xrt_layer_equirect2_data *eq2 = &layer_data->equirect2;
	const uint32_t array_index = eq2->sub.array_index;
	const struct comp_swapchain_image *image = get_layer_image(layer, 0, eq2->sub.image_index);

	// Image to use.
	src_samplers[cur_image] = clamp_to_edge;
	src_image_views[cur_image] = get_image_view(image, layer_data->flags, array_index);

	// Used for Subimage and OpenGL flip.
	set_post_transform_rect(                           //
	    layer_data,                                    // data
	    &eq2->sub.norm_rect,                           // src_norm_rect
	    false,                                         // invert_flip
	    &ubo_data->layers[cur_layer].post_transforms); // out_norm_rect

	struct xrt_vec3 scale = {1.f, 1.f, 1.f};

	struct xrt_matrix_4x4 model;
	math_matrix_4x4_model(&eq2->pose, &scale, &model);

	struct xrt_matrix_4x4 model_inv;
	math_matrix_4x4_inverse(&model, &model_inv);

	const struct xrt_matrix_4x4 *v = is_layer_view_space(layer_data) ? eye_view_mat : world_view_mat;

	struct xrt_matrix_4x4 v_inv;
	math_matrix_4x4_inverse(v, &v_inv);

	math_matrix_4x4_multiply(&model_inv, &v_inv, &ubo_data->layers[cur_layer].mv_inverse);

	// Simplifies the shader.
	if (eq2->radius >= INFINITY) {
		ubo_data->layers[cur_layer].eq2_data.radius = 0.f;
	} else {
		ubo_data->layers[cur_layer].eq2_data.radius = eq2->radius;
	}

	ubo_data->layers[cur_layer].eq2_data.central_horizontal_angle = eq2->central_horizontal_angle;
	ubo_data->layers[cur_layer].eq2_data.upper_vertical_angle = eq2->upper_vertical_angle;
	ubo_data->layers[cur_layer].eq2_data.lower_vertical_angle = eq2->lower_vertical_angle;

	ubo_data->layers[cur_layer].image_info.color_image_index = cur_image;
	cur_image++;

	*out_cur_image = cur_image;
}

static inline void
calc_new_to_source_view_matrix(const struct xrt_pose *source_pose,
                               const struct xrt_pose *new_pose,
                               struct xrt_matrix_4x4 *out_matrix)
{
	const struct xrt_vec3 unit_scale = {1.0f, 1.0f, 1.0f};

	// OpenXR view poses are view-to-world transforms. Compose the scanout-begin
	// view-to-world transform with the submitted source world-to-view transform.
	// The result maps a ray/point in the new view directly into source-view
	// coordinates, including the translational component needed for parallax.
	struct xrt_matrix_4x4 new_to_world;
	struct xrt_matrix_4x4 world_to_source;
	math_matrix_4x4_model(new_pose, &unit_scale, &new_to_world);
	math_matrix_4x4_view_from_pose(source_pose, &world_to_source);
	math_matrix_4x4_multiply(&world_to_source, &new_to_world, out_matrix);
}

/*!
 * Record the Metal variable-rasterization-rate source map, if any, for a
 * projection layer in the layer squasher. Returns false if the layer carries a
 * map that cannot be applied, in which case it must not be composited.
 */
static bool
set_cs_projection_foveation(const struct xrt_layer_data *layer_data,
                            uint32_t view_index,
                            uint32_t cur_layer,
                            struct render_compute_layer_foveation_ubo_data *foveation_data,
                            uint32_t *inout_slot_count)
{
	// Depth layers never carry a source map, see oxr_session_frame_end.c.
	if (layer_data->type != XRT_LAYER_PROJECTION) {
		return true;
	}

	const struct xrt_layer_projection_view_data *vd = NULL;
	view_index_to_projection_data(view_index, layer_data, &vd);
	const struct xrt_foveation_map_data *map = &vd->foveation;
	if (map->enabled == 0) {
		return true;
	}

	if (map->boundary_count != XRT_FOVEATION_MAP_BOUNDARY_COUNT ||
	    *inout_slot_count >= RENDER_MAX_FOVEATED_LAYERS) {
		static bool logged = false;
		if (!logged) {
			U_LOG_E("Skipping foveated projection layer %u: %s (logged once)", cur_layer,
			        map->boundary_count != XRT_FOVEATION_MAP_BOUNDARY_COUNT ? "invalid map"
			                                                                : "too many foveated layers");
			logged = true;
		}
		return false;
	}

	const uint32_t slot = (*inout_slot_count)++;
	for (uint32_t i = 0; i < XRT_FOVEATION_MAP_BOUNDARY_COUNT; ++i) {
		const uint32_t packed = slot * RENDER_FOVEATION_BOUNDARY_VEC4_COUNT + i / 4u;
		foveation_data->x[packed].v[i % 4u] = map->x[i];
		foveation_data->y[packed].v[i % 4u] = map->y[i];
	}
	foveation_data->layer_slot[cur_layer] = slot + 1u;

	return true;
}

/// Data setup for a projection layer
static inline void
do_cs_projection_layer(const struct comp_layer *layer,
                       const struct xrt_pose *world_pose_scanout_begin,
                       uint32_t view_index,
                       uint32_t cur_layer,
                       uint32_t cur_image,
                       VkSampler clamp_to_edge,
                       VkSampler nearest_clamp_to_edge,
                       VkSampler clamp_to_border_black,
                       VkSampler src_samplers[RENDER_MAX_IMAGES_SIZE],
                       VkImageView src_image_views[RENDER_MAX_IMAGES_SIZE],
                       struct render_compute_layer_ubo_data *ubo_data,
                       bool do_timewarp,
                       uint32_t *out_cur_image)
{
	const struct xrt_layer_data *layer_data = &layer->data;
	const struct xrt_layer_projection_view_data *vd = NULL;
	const struct xrt_layer_depth_data *dvd = NULL;

	if (layer_data->type == XRT_LAYER_PROJECTION) {
		view_index_to_projection_data(view_index, layer_data, &vd);
	} else {
		view_index_to_depth_data(view_index, layer_data, &vd, &dvd);
	}

	uint32_t sc_array_index = is_view_index_right(view_index) ? 1 : 0;
	uint32_t array_index = vd->sub.array_index;
	const struct comp_swapchain_image *image = get_layer_image(layer, sc_array_index, vd->sub.image_index);

	// Color
	src_samplers[cur_image] = clamp_to_border_black;
	src_image_views[cur_image] = get_image_view(image, layer_data->flags, array_index);
	ubo_data->layers[cur_layer + 0].image_info.color_image_index = cur_image++;
	ubo_data->layers[cur_layer].image_info.depth_image_index = 0;
	ubo_data->layers[cur_layer].image_info.has_depth = 0;

	// Depth
	if (layer_data->type == XRT_LAYER_PROJECTION_DEPTH && render_compute_depth_reprojection_enabled()) {
		uint32_t d_array_index = dvd->sub.array_index;
		const struct comp_swapchain_image *d_image =
		    get_layer_depth_image(layer, sc_array_index, dvd->sub.image_index);

		src_samplers[cur_image] = nearest_clamp_to_edge; // Do not interpolate across depth discontinuities.
		src_image_views[cur_image] = get_image_view(d_image, layer_data->flags, d_array_index);
		ubo_data->layers[cur_layer + 0].image_info.depth_image_index = cur_image++;
		ubo_data->layers[cur_layer].image_info.has_depth = 1;

		ubo_data->layers[cur_layer].projection_depth.min_depth = dvd->min_depth;
		ubo_data->layers[cur_layer].projection_depth.max_depth = dvd->max_depth;
		ubo_data->layers[cur_layer].projection_depth.near_z = dvd->near_z;
		ubo_data->layers[cur_layer].projection_depth.far_z = dvd->far_z;

		set_post_transform_rect(layer_data, &dvd->sub.norm_rect, false,
		                        &ubo_data->layers[cur_layer].projection_depth_post_transform);
		render_calc_uv_to_tangent_lengths_rect(&vd->fov,
		                                       &ubo_data->layers[cur_layer].projection_source_uv_to_tanangle);
		calc_new_to_source_view_matrix(&vd->pose, world_pose_scanout_begin,
		                               &ubo_data->layers[cur_layer].projection_new_to_source_view);
	}

	// Chroma key - per layer settings
	const struct xrt_layer_chroma_key_data *ck = (layer_data->type == XRT_LAYER_PROJECTION_DEPTH)
	                                                 ? &layer_data->depth.chroma_key
	                                                 : &layer_data->proj.chroma_key;
	ubo_data->layers[cur_layer].chroma_key.hsv_min_h = ck->hsv_min.h;
	ubo_data->layers[cur_layer].chroma_key.hsv_min_s = ck->hsv_min.s;
	ubo_data->layers[cur_layer].chroma_key.hsv_min_v = ck->hsv_min.v;
	ubo_data->layers[cur_layer].chroma_key.hsv_max_h = ck->hsv_max.h;
	ubo_data->layers[cur_layer].chroma_key.hsv_max_s = ck->hsv_max.s;
	ubo_data->layers[cur_layer].chroma_key.hsv_max_v = ck->hsv_max.v;
	ubo_data->layers[cur_layer].chroma_key.curve = ck->curve;
	ubo_data->layers[cur_layer].chroma_key.despill = ck->despill;

	set_post_transform_rect(                           //
	    layer_data,                                    // data
	    &vd->sub.norm_rect,                            // src_norm_rect
	    false,                                         // invert_flip
	    &ubo_data->layers[cur_layer].post_transforms); // out_norm_rect

	// unused if timewarp is off
	if (do_timewarp) {
		render_calc_time_warp_matrix(                 //
		    &vd->pose,                                //
		    &vd->fov,                                 //
		    world_pose_scanout_begin,                 //
		    &ubo_data->layers[cur_layer].transforms); //
	} else {
		render_calc_time_warp_projection(             //
		    &vd->fov,                                 //
		    &ubo_data->layers[cur_layer].transforms); //
	}

	*out_cur_image = cur_image;
}

/// Data setup for a quad layer
static inline void
do_cs_quad_layer(const struct comp_layer *layer,
                 const struct xrt_matrix_4x4 *eye_view_mat,
                 const struct xrt_matrix_4x4 *world_view_mat,
                 const struct xrt_normalized_rect *pre_transform,
                 const struct render_viewport_data *target_view,
                 bool use_quad_bounds,
                 uint32_t view_index,
                 uint32_t cur_layer,
                 uint32_t cur_image,
                 VkSampler clamp_to_edge,
                 VkSampler clamp_to_border_black,
                 VkSampler src_samplers[RENDER_MAX_IMAGES_SIZE],
                 VkImageView src_image_views[RENDER_MAX_IMAGES_SIZE],
                 struct render_compute_layer_ubo_data *ubo_data,
                 uint32_t *out_cur_image)
{
	const struct xrt_layer_data *layer_data = &layer->data;
	const struct xrt_layer_quad_data *q = &layer_data->quad;
	const uint32_t array_index = q->sub.array_index;
	const struct comp_swapchain_image *image = get_layer_image(layer, 0, q->sub.image_index);

	// Image to use.
	src_samplers[cur_image] = clamp_to_edge;
	src_image_views[cur_image] = get_image_view(image, layer_data->flags, array_index);

	// Set the normalized post transform values.
	struct xrt_normalized_rect post_transform = XRT_STRUCT_INIT;

	// Used for Subimage and OpenGL flip.
	set_post_transform_rect( //
	    layer_data,          // data
	    &q->sub.norm_rect,   // src_norm_rect
	    true,                // invert_flip
	    &post_transform);    // out_norm_rect

	// Is this layer viewspace or not.
	const struct xrt_matrix_4x4 *view_mat = is_layer_view_space(layer_data) ? eye_view_mat : world_view_mat;

	// Transform quad pose into view space.
	struct xrt_vec3 quad_position = XRT_STRUCT_INIT;
	math_matrix_4x4_transform_vec3(view_mat, &layer_data->quad.pose.position, &quad_position);

	// neutral quad layer faces +z, towards the user
	struct xrt_vec3 normal = (struct xrt_vec3){.x = 0, .y = 0, .z = 1};

	// rotation of the quad normal in world space
	struct xrt_quat rotation = layer_data->quad.pose.orientation;
	math_quat_rotate_vec3(&rotation, &normal, &normal);

	/*
	 * normal is a vector that originates on the plane, not on the origin.
	 * Instead of using the inverse quad transform to transform it into view space we can
	 * simply add up vectors:
	 *
	 * combined_normal [in world space] = plane_origin [in world space] + normal [in plane
	 * space] [with plane in world space]
	 *
	 * Then combined_normal can be transformed to view space via view matrix and a new
	 * normal_view_space retrieved:
	 *
	 * normal_view_space = combined_normal [in view space] - plane_origin [in view space]
	 */
	struct xrt_vec3 normal_view_space = normal;
	math_vec3_accum(&layer_data->quad.pose.position, &normal_view_space);
	math_matrix_4x4_transform_vec3(view_mat, &normal_view_space, &normal_view_space);
	math_vec3_subtract(&quad_position, &normal_view_space);

	struct xrt_vec3 scale = {1.f, 1.f, 1.f};
	struct xrt_matrix_4x4 plane_transform_view_space, inverse_quad_transform;
	math_matrix_4x4_model(&layer_data->quad.pose, &scale, &plane_transform_view_space);
	math_matrix_4x4_multiply(view_mat, &plane_transform_view_space, &plane_transform_view_space);
	math_matrix_4x4_inverse(&plane_transform_view_space, &inverse_quad_transform);

	// Write all of the UBO data.
	ubo_data->layers[cur_layer].post_transforms = post_transform;
	ubo_data->layers[cur_layer].quad_extent.val = layer_data->quad.size;
	ubo_data->layers[cur_layer].quad_position.val = quad_position;
	ubo_data->layers[cur_layer].quad_normal.val = normal_view_space;
	ubo_data->layers[cur_layer].inverse_quad_transform = inverse_quad_transform;
	if (use_quad_bounds) {
		render_quad_view_bounds(&plane_transform_view_space, &q->size, pre_transform, target_view->w,
		                        target_view->h, ubo_data->layers[cur_layer].mv_inverse.v);
	}

	ubo_data->layers[cur_layer].image_info.color_image_index = cur_image;
	cur_image++;

	*out_cur_image = cur_image;
}

static void
crc_clear_output(struct render_compute *render, const struct comp_render_dispatch_data *d)
{
	if (d->target.view_count > XRT_MAX_VIEWS) {
		U_LOG_E("Only supports max %d views!", XRT_MAX_VIEWS);
		assert(d->target.view_count <= XRT_MAX_VIEWS);
		return;
	}

	struct render_viewport_data target_viewport_datas[XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < d->target.view_count; ++i) {
		target_viewport_datas[i] = d->views[i].target.viewport_data;
	}


	render_compute_clear(          //
	    render,                    //
	    d->target.cs.image,        //
	    d->target.cs.storage_view, // target_image_view
	    d->target.cs.final_layout, // final_layout
	    target_viewport_datas);    // views
}

/*
 *
 * Compute distortion helpers.
 *
 */

/// For use after squashing layers
static void
crc_distortion_after_squash(struct render_compute *render, const struct comp_render_dispatch_data *d)
{
	if (d->target.view_count > XRT_MAX_VIEWS) {
		U_LOG_E("Only supports max %d views!", XRT_MAX_VIEWS);
		assert(d->target.view_count <= XRT_MAX_VIEWS);
		return;
	}
	VkSampler clamp_to_border_black = render->r->samplers.clamp_to_border_black;

	// Data to fill in.
	VkImageView src_image_views[XRT_MAX_VIEWS];
	VkSampler src_samplers[XRT_MAX_VIEWS];
	struct render_viewport_data target_viewport_datas[XRT_MAX_VIEWS];
	struct xrt_normalized_rect src_norm_rects[XRT_MAX_VIEWS];
	struct xrt_fov src_fovs[XRT_MAX_VIEWS];
	struct xrt_pose world_poses_scanout_begin[XRT_MAX_VIEWS];
	struct xrt_pose world_poses_scanout_end[XRT_MAX_VIEWS];

	for (uint32_t i = 0; i < d->target.view_count; i++) {
		// Data to be filled in.
		VkImageView src_image_view;
		struct render_viewport_data viewport_data;
		struct xrt_normalized_rect src_norm_rect;

		// Gather data.
		src_image_view = d->views[i].squash_as_src.sample_view;
		src_norm_rect = d->views[i].squash_as_src.norm_rect;
		viewport_data = d->views[i].target.viewport_data;

		// Fill in data.
		src_image_views[i] = src_image_view;
		src_norm_rects[i] = src_norm_rect;
		src_samplers[i] = clamp_to_border_black;
		target_viewport_datas[i] = viewport_data;

		if (d->do_timewarp) {
			world_poses_scanout_begin[i] = d->views[i].world_pose_scanout_begin;
			world_poses_scanout_end[i] = d->views[i].world_pose_scanout_end;
			src_fovs[i] = d->views[i].fov;
		}
	}

	if (!d->do_timewarp) {
		render_compute_projection_no_timewarp( //
		    render,                            //
		    src_samplers,                      //
		    src_image_views,                   //
		    src_norm_rects,                    //
		    NULL,                              // src_foveation
		    d->target.cs.image,                //
		    d->target.cs.storage_view,         // target_image_view
		    d->target.cs.final_layout,         // target_final_layout
		    target_viewport_datas);            // views
	} else {
		render_compute_projection_scanout_compensation( //
		    render,                                     //
		    src_samplers,                               //
		    src_image_views,                            //
		    src_norm_rects,                             //
		    NULL,                                       // src_foveation
		    src_fovs,                                   //
		    world_poses_scanout_begin,                  //
		    world_poses_scanout_end,                    //
		    d->target.cs.image,                         //
		    d->target.cs.storage_view,                  // target_image_view
		    d->target.cs.final_layout,                  // target_final_layout
		    target_viewport_datas);                     // views
	}
}

/// Quad-view fast path: context and inset in one distortion pass.
static void
crc_distortion_quad_fast_path(struct render_compute *render,
                              const struct comp_render_dispatch_data *d,
                              const struct comp_layer *context,
                              const struct comp_layer *inset)
{
	VkSampler clamp_to_border_black = render->r->samplers.clamp_to_border_black;
	VkImageView src_image_views[XRT_MAX_VIEWS];
	VkSampler src_samplers[XRT_MAX_VIEWS];
	VkImageView inset_image_views[XRT_MAX_VIEWS];
	VkSampler inset_samplers[XRT_MAX_VIEWS];
	struct xrt_normalized_rect src_norm_rects[XRT_MAX_VIEWS];
	struct xrt_normalized_rect inset_norm_rects[XRT_MAX_VIEWS];
	struct render_viewport_data target_viewport_datas[XRT_MAX_VIEWS];
	struct xrt_fov src_fovs[XRT_MAX_VIEWS];
	struct xrt_fov inset_fovs[XRT_MAX_VIEWS];
	struct xrt_pose src_poses[XRT_MAX_VIEWS];
	struct xrt_pose world_poses_scanout_begin[XRT_MAX_VIEWS];
	struct xrt_pose world_poses_scanout_end[XRT_MAX_VIEWS];

	for (uint32_t i = 0; i < d->target.view_count; i++) {
		const struct xrt_layer_projection_view_data *cv = &context->data.proj.v[i];
		const struct xrt_layer_projection_view_data *iv = &inset->data.proj.v[i];

#ifdef XRT_OS_OSX
		cmd_sample_projection_source_image(render, context, i, cv->sub.image_index, cv->sub.array_index);
#endif
		const struct comp_swapchain_image *c_image = get_layer_image(context, i, cv->sub.image_index);
		const struct comp_swapchain_image *i_image = get_layer_image(inset, i, iv->sub.image_index);
		src_image_views[i] = get_image_view(c_image, context->data.flags, cv->sub.array_index);
		inset_image_views[i] = get_image_view(i_image, inset->data.flags, iv->sub.array_index);
		src_samplers[i] = clamp_to_border_black;
		inset_samplers[i] = clamp_to_border_black;

		// No layer squasher has handled this for us already.
		src_norm_rects[i] = cv->sub.norm_rect;
		if (context->data.flip_y) {
			src_norm_rects[i].y += src_norm_rects[i].h;
			src_norm_rects[i].h = -src_norm_rects[i].h;
		}
		inset_norm_rects[i] = iv->sub.norm_rect;
		if (inset->data.flip_y) {
			inset_norm_rects[i].y += inset_norm_rects[i].h;
			inset_norm_rects[i].h = -inset_norm_rects[i].h;
		}

		target_viewport_datas[i] = d->views[i].target.viewport_data;
		src_fovs[i] = cv->fov;
		inset_fovs[i] = iv->fov;
		src_poses[i] = cv->pose;
		world_poses_scanout_begin[i] = d->views[i].world_pose_scanout_begin;
		world_poses_scanout_end[i] = d->views[i].world_pose_scanout_end;
	}

	render_compute_projection_inset( //
	    render,                      //
	    src_samplers,                //
	    src_image_views,             //
	    src_norm_rects,              //
	    inset_samplers,              //
	    inset_image_views,           //
	    inset_norm_rects,            //
	    src_poses,                   //
	    src_fovs,                    //
	    inset_fovs,                  //
	    world_poses_scanout_begin,   //
	    world_poses_scanout_end,     //
	    d->do_timewarp,              //
	    d->target.cs.image,          //
	    d->target.cs.storage_view,   //
	    d->target.cs.final_layout,   //
	    target_viewport_datas);      //
}

/// Fast path
static void
crc_distortion_fast_path(struct render_compute *render,
                         const struct comp_render_dispatch_data *d,
                         const struct comp_layer *layer,
                         const struct xrt_layer_projection_view_data *vds[XRT_MAX_VIEWS])
{
	if (d->target.view_count > XRT_MAX_VIEWS) {
		U_LOG_E("Only supports max %d views!", XRT_MAX_VIEWS);
		assert(d->target.view_count <= XRT_MAX_VIEWS);
		return;
	}

	// Fetch from this data.
	const struct xrt_layer_data *data = &layer->data;

	VkSampler clamp_to_border_black = render->r->samplers.clamp_to_border_black;

	// Data to fill in.
	VkImageView src_image_views[XRT_MAX_VIEWS];
	VkSampler src_samplers[XRT_MAX_VIEWS];
	VkImageView depth_image_views[XRT_MAX_VIEWS];
	VkSampler depth_samplers[XRT_MAX_VIEWS];
	struct render_viewport_data target_viewport_datas[XRT_MAX_VIEWS];
	struct xrt_normalized_rect src_norm_rects[XRT_MAX_VIEWS];
	struct xrt_foveation_map_data src_foveation[XRT_MAX_VIEWS] = {0};
	struct xrt_normalized_rect depth_norm_rects[XRT_MAX_VIEWS];
	struct xrt_layer_depth_data depth_datas[XRT_MAX_VIEWS];
	struct xrt_fov src_fovs[XRT_MAX_VIEWS];
	struct xrt_pose src_poses[XRT_MAX_VIEWS];
	struct xrt_pose world_poses_scanout_begin[XRT_MAX_VIEWS];
	struct xrt_pose world_poses_scanout_end[XRT_MAX_VIEWS];

	for (uint32_t i = 0; i < d->target.view_count; i++) {
		// Data to be filled in.
		VkImageView src_image_view;
		struct render_viewport_data viewport_data;
		struct xrt_normalized_rect src_norm_rect;
		struct xrt_fov src_fov;
		struct xrt_pose src_pose;
		struct xrt_pose world_pose_scanout_begin;
		struct xrt_pose world_pose_scanout_end;
		uint32_t array_index = vds[i]->sub.array_index;
		const struct comp_swapchain_image *image = get_layer_image(layer, i, vds[i]->sub.image_index);

#ifdef XRT_OS_OSX
		cmd_sample_projection_source_image(render, layer, i, vds[i]->sub.image_index, array_index);
#endif

		// Gather data.
		src_image_view = get_image_view(image, data->flags, array_index);
		src_norm_rect = vds[i]->sub.norm_rect;
		viewport_data = d->views[i].target.viewport_data;
		src_fov = vds[i]->fov;
		src_pose = vds[i]->pose;
		world_pose_scanout_begin = d->views[i].world_pose_scanout_begin;
		world_pose_scanout_end = d->views[i].world_pose_scanout_end;

		// No layer squasher has handled this for us already
		if (data->flip_y) {
			src_norm_rect.y += src_norm_rect.h;
			src_norm_rect.h = -src_norm_rect.h;
		}

		// Fill in data.
		src_image_views[i] = src_image_view;
		src_norm_rects[i] = src_norm_rect;
		src_foveation[i] = vds[i]->foveation;
		src_samplers[i] = clamp_to_border_black;
		target_viewport_datas[i] = viewport_data;
		src_fovs[i] = src_fov;
		src_poses[i] = src_pose;
		world_poses_scanout_begin[i] = world_pose_scanout_begin;
		world_poses_scanout_end[i] = world_pose_scanout_end;

		if (data->type == XRT_LAYER_PROJECTION_DEPTH) {
			const struct xrt_layer_depth_data *dvd = NULL;
			const struct xrt_layer_projection_view_data *unused_vd = NULL;
			view_index_to_depth_data(i, data, &unused_vd, &dvd);

			const uint32_t d_array_index = dvd->sub.array_index;
			const struct comp_swapchain_image *d_image =
			    get_layer_depth_image(layer, i, dvd->sub.image_index);
			depth_image_views[i] = get_image_view(d_image, data->flags, d_array_index);
			// Never interpolate depth across geometry boundaries: fabricated
			// intermediate Z values are most damaging exactly at disocclusions.
			depth_samplers[i] = render->r->samplers.nearest_clamp_to_edge;
			set_post_transform_rect(data, &dvd->sub.norm_rect, false, &depth_norm_rects[i]);
			depth_datas[i] = *dvd;
		}
	}

	if (!d->do_timewarp) {
		render_compute_projection_no_timewarp( //
		    render,                            //
		    src_samplers,                      //
		    src_image_views,                   //
		    src_norm_rects,                    //
		    src_foveation,                     //
		    d->target.cs.image,                //
		    d->target.cs.storage_view,         //
		    d->target.cs.final_layout,         //
		    target_viewport_datas);            //
	} else if (data->type == XRT_LAYER_PROJECTION &&
	           render_depth_mesh_asw_motion_for_policy(
	               ((uint32_t)data->flags & XRT_LAYER_COMPOSITION_ASW_MASK) >> XRT_LAYER_COMPOSITION_ASW_SHIFT,
	               false) &&
	           d->target.view_count == 2) {
		struct render_depth_mesh_input dmi = XRT_STRUCT_INIT;
		dmi.source_display_ns = data->timestamp;
		dmi.target_display_ns = d->target_display_ns;
		dmi.asw_policy =
		    ((uint32_t)data->flags & XRT_LAYER_COMPOSITION_ASW_MASK) >> XRT_LAYER_COMPOSITION_ASW_SHIFT;
		for (uint32_t i = 0; i < 2; ++i) {
			struct render_depth_mesh_eye_input *e = &dmi.eyes[i];
			e->color_sampler = src_samplers[i];
			e->color_view = src_image_views[i];
			e->color_norm_rect = src_norm_rects[i];
			e->src_pose = src_poses[i];
			e->src_fov = src_fovs[i];
			e->target_pose = world_poses_scanout_begin[i];
			e->target_fov = src_fovs[i];
			e->target_extent.width = target_viewport_datas[i].w;
			e->target_extent.height = target_viewport_datas[i].h;
		}
		VkImageView warped_views[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
		if (render_depth_mesh_run(render->r, render->r->cmd, &dmi, warped_views)) {
			struct xrt_normalized_rect full_rects[XRT_MAX_VIEWS];
			for (uint32_t i = 0; i < 2; ++i) {
				full_rects[i] = (struct xrt_normalized_rect){0.0f, 0.0f, 1.0f, 1.0f};
			}
			render_compute_projection_timewarp( //
			    render,                         //
			    src_samplers,                   //
			    warped_views,                   //
			    full_rects,                     //
			    NULL,                           //
			    world_poses_scanout_begin,      //
			    src_fovs,                       //
			    world_poses_scanout_begin,      //
			    world_poses_scanout_end,        //
			    d->target.cs.image,             //
			    d->target.cs.storage_view,      //
			    d->target.cs.final_layout,      //
			    target_viewport_datas);         //
		} else {
			render_compute_projection_timewarp( //
			    render,                         //
			    src_samplers,                   //
			    src_image_views,                //
			    src_norm_rects,                 //
			    src_foveation,                  //
			    src_poses,                      //
			    src_fovs,                       //
			    world_poses_scanout_begin,      //
			    world_poses_scanout_end,        //
			    d->target.cs.image,             //
			    d->target.cs.storage_view,      //
			    d->target.cs.final_layout,      //
			    target_viewport_datas);         //
		}
	} else if (data->type == XRT_LAYER_PROJECTION_DEPTH && d->target.view_count == 2 &&
	           (render_depth_mesh_enabled() ||
	            render_depth_mesh_asw_motion_for_policy(
	                ((uint32_t)data->flags & XRT_LAYER_COMPOSITION_ASW_MASK) >> XRT_LAYER_COMPOSITION_ASW_SHIFT,
	                true))) {
		struct render_depth_mesh_input dmi = XRT_STRUCT_INIT;
		dmi.source_display_ns = data->timestamp;
		dmi.target_display_ns = d->target_display_ns;
		dmi.asw_policy =
		    ((uint32_t)data->flags & XRT_LAYER_COMPOSITION_ASW_MASK) >> XRT_LAYER_COMPOSITION_ASW_SHIFT;
		bool depth_ok = true;
		for (uint32_t i = 0; i < 2; ++i) {
			if (depth_datas[i].sub.rect.extent.w <= 0 || depth_datas[i].sub.rect.extent.h <= 0) {
				depth_ok = false;
				break;
			}
			struct render_depth_mesh_eye_input *e = &dmi.eyes[i];
			e->color_sampler = src_samplers[i];
			e->color_view = src_image_views[i];
			e->color_norm_rect = src_norm_rects[i];
			e->depth_sampler = depth_samplers[i];
			e->depth_view = depth_image_views[i];
			e->depth_norm_rect = depth_norm_rects[i];
			e->depth_data = depth_datas[i];
			e->depth_extent.width = (uint32_t)depth_datas[i].sub.rect.extent.w;
			e->depth_extent.height = (uint32_t)depth_datas[i].sub.rect.extent.h;
			e->src_pose = src_poses[i];
			e->src_fov = src_fovs[i];
			e->target_pose = world_poses_scanout_begin[i];
			e->target_fov = src_fovs[i];
			e->target_extent.width = target_viewport_datas[i].w;
			e->target_extent.height = target_viewport_datas[i].h;
		}
		VkImageView warped_views[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
		if (depth_ok && render_depth_mesh_run(render->r, render->r->cmd, &dmi, warped_views)) {
			struct xrt_normalized_rect full_rects[XRT_MAX_VIEWS];
			for (uint32_t i = 0; i < 2; ++i) {
				full_rects[i] = (struct xrt_normalized_rect){0.0f, 0.0f, 1.0f, 1.0f};
			}
			render_compute_projection_timewarp( //
			    render,                         //
			    src_samplers,                   //
			    warped_views,                   //
			    full_rects,                     //
			    NULL,                           //
			    world_poses_scanout_begin,      //
			    src_fovs,                       //
			    world_poses_scanout_begin,      //
			    world_poses_scanout_end,        //
			    d->target.cs.image,             //
			    d->target.cs.storage_view,      //
			    d->target.cs.final_layout,      //
			    target_viewport_datas);         //
		} else {
			render_compute_projection_timewarp_depth( //
			    render,                               //
			    src_samplers,                         //
			    src_image_views,                      //
			    src_norm_rects,                       //
			    depth_samplers,                       //
			    depth_image_views,                    //
			    depth_norm_rects,                     //
			    depth_datas,                          //
			    src_poses,                            //
			    src_fovs,                             //
			    world_poses_scanout_begin,            //
			    world_poses_scanout_end,              //
			    d->target.cs.image,                   //
			    d->target.cs.storage_view,            //
			    d->target.cs.final_layout,            //
			    target_viewport_datas);               //
		}
	} else if (data->type == XRT_LAYER_PROJECTION_DEPTH) {
		render_compute_projection_timewarp_depth( //
		    render,                               //
		    src_samplers,                         //
		    src_image_views,                      //
		    src_norm_rects,                       //
		    depth_samplers,                       //
		    depth_image_views,                    //
		    depth_norm_rects,                     //
		    depth_datas,                          //
		    src_poses,                            //
		    src_fovs,                             //
		    world_poses_scanout_begin,            //
		    world_poses_scanout_end,              //
		    d->target.cs.image,                   //
		    d->target.cs.storage_view,            //
		    d->target.cs.final_layout,            //
		    target_viewport_datas);               //
	} else {
		render_compute_projection_timewarp( //
		    render,                         //
		    src_samplers,                   //
		    src_image_views,                //
		    src_norm_rects,                 //
		    src_foveation,                  //
		    src_poses,                      //
		    src_fovs,                       //
		    world_poses_scanout_begin,      //
		    world_poses_scanout_end,        //
		    d->target.cs.image,             //
		    d->target.cs.storage_view,      //
		    d->target.cs.final_layout,      //
		    target_viewport_datas);         //
	}
}


/*
 *
 * 'Exported' function(s).
 *
 */

void
comp_render_cs_layer(struct render_compute *render,
                     uint32_t view_index,
                     const struct comp_layer *layers,
                     const uint32_t layer_count,
                     const struct xrt_normalized_rect *pre_transform,
                     const struct xrt_pose *world_pose_scanout_begin,
                     const struct xrt_pose *world_pose_scanout_end,
                     const struct xrt_pose *eye_pose,
                     VkImage target_image,
                     VkImageView target_image_view,
                     const struct render_viewport_data *target_view,
                     bool do_timewarp)
{
	VkSampler clamp_to_edge = render->r->samplers.clamp_to_edge;
	VkSampler nearest_clamp_to_edge = render->r->samplers.nearest_clamp_to_edge;
	VkSampler clamp_to_border_black = render->r->samplers.clamp_to_border_black;

	// Not the transform of the views, but the inverse: actual view matrices.
	struct xrt_matrix_4x4 world_view_mat_scanout_begin, eye_view;
	math_matrix_4x4_view_from_pose(world_pose_scanout_begin, &world_view_mat_scanout_begin);
	math_matrix_4x4_view_from_pose(eye_pose, &eye_view);

	struct render_buffer *ubo = &render->r->compute.layer.ubos[view_index];
	struct render_compute_layer_ubo_data *ubo_data = ubo->mapped;
	struct render_buffer *foveation_ubo = &render->r->compute.layer.foveation_ubos[view_index];
	struct render_compute_layer_foveation_ubo_data *foveation_data = foveation_ubo->mapped;
	uint32_t foveation_slot_count = 0;
	U_ZERO_ARRAY(foveation_data->layer_slot);

	// Tightly pack layers in data struct.
	uint32_t cur_layer = 0;

	// Tightly pack color and optional depth images.
	uint32_t cur_image = 0;
	VkSampler src_samplers[RENDER_MAX_IMAGES_SIZE];
	VkImageView src_image_views[RENDER_MAX_IMAGES_SIZE];

	ubo_data->view = *target_view;
	ubo_data->pre_transform = *pre_transform;

	// Initialize chroma key settings for all layers to zero
	for (uint32_t i = 0; i < RENDER_MAX_LAYERS; i++) {
		ubo_data->layers[i].chroma_key = (struct render_chroma_key_info){0};
	}

	for (uint32_t c_layer_i = 0; c_layer_i < layer_count; c_layer_i++) {
		const struct comp_layer *layer = &layers[c_layer_i];
		const struct xrt_layer_data *data = &layer->data;

		if (!is_layer_view_visible(data, view_index)) {
			continue;
		}

		/*!
		 * Stop compositing layers if device's sampled image limit is
		 * reached. For most hardware this isn't a problem, most have
		 * well over 32 max samplers. But notably the RPi4 only have 16
		 * which is a limit we may run into. But if you got 16+ layers
		 * on a RPi4 you have more problems then max samplers.
		 */
		uint32_t required_image_samplers;
		switch (data->type) {
		case XRT_LAYER_CYLINDER: required_image_samplers = 1; break;
		case XRT_LAYER_EQUIRECT2: required_image_samplers = 1; break;
		case XRT_LAYER_PROJECTION: required_image_samplers = 1; break;
		case XRT_LAYER_PROJECTION_DEPTH: required_image_samplers = 2; break;
		case XRT_LAYER_QUAD: required_image_samplers = 1; break;
		default:
			VK_ERROR(render->r->vk, "Skipping layer #%u, unknown type: %u", c_layer_i, data->type);
			continue; // Skip this layer if don't know about it.
		}

		//! Exit loop if shader cannot receive more image samplers
		if (cur_image + required_image_samplers > render->r->compute.layer.image_array_size) {
			break;
		}

		switch (data->type) {
		case XRT_LAYER_CYLINDER:
			do_cs_cylinder_layer(              //
			    layer,                         // layer
			    &eye_view,                     // eye_view_mat
			    &world_view_mat_scanout_begin, // world_view_mat
			    view_index,                    // view_index
			    cur_layer,                     // cur_layer
			    cur_image,                     // cur_image
			    clamp_to_edge,                 // clamp_to_edge
			    clamp_to_border_black,         // clamp_to_border_black
			    src_samplers,                  // src_samplers
			    src_image_views,               // src_image_views
			    ubo_data,                      // ubo_data
			    &cur_image);                   // out_cur_image
			break;
		case XRT_LAYER_EQUIRECT2:
			do_cs_equirect2_layer(             //
			    layer,                         // layer
			    &eye_view,                     // eye_view_mat
			    &world_view_mat_scanout_begin, // world_view_mat
			    view_index,                    // view_index
			    cur_layer,                     // cur_layer
			    cur_image,                     // cur_image
			    clamp_to_edge,                 // clamp_to_edge
			    clamp_to_border_black,         // clamp_to_border_black
			    src_samplers,                  // src_samplers
			    src_image_views,               // src_image_views
			    ubo_data,                      // ubo_data
			    &cur_image);                   // out_cur_image
			break;
		case XRT_LAYER_PROJECTION_DEPTH:
		case XRT_LAYER_PROJECTION: {
			if (!set_cs_projection_foveation(data, view_index, cur_layer, foveation_data,
			                                 &foveation_slot_count)) {
				continue; // Never sample a compacted image with the wrong transform.
			}
			do_cs_projection_layer(       //
			    layer,                    // layer
			    world_pose_scanout_begin, // world_pose_scanout_begin
			    view_index,               // view_index
			    cur_layer,                // cur_layer
			    cur_image,                // cur_image
			    clamp_to_edge,            // clamp_to_edge
			    nearest_clamp_to_edge,    // nearest_clamp_to_edge
			    clamp_to_border_black,    // clamp_to_border_black
			    src_samplers,             // src_samplers
			    src_image_views,          // src_image_views
			    ubo_data,                 // ubo_data
			    do_timewarp,              // do_timewarp
			    &cur_image);              // out_cur_image
		} break;
		case XRT_LAYER_QUAD: {
			do_cs_quad_layer(                                 //
			    layer,                                        // layer
			    &eye_view,                                    // eye_view_mat
			    &world_view_mat_scanout_begin,                // world_view_mat_scanout_begin
			    pre_transform,                                // view UV to tangent transform
			    target_view,                                  // pixel margin
			    render->r->compute.layer.quad_bounds_enabled, // opt-in pipeline variant
			    view_index,                                   // view_index
			    cur_layer,                                    // cur_layer
			    cur_image,                                    // cur_image
			    clamp_to_edge,                                // clamp_to_edge
			    clamp_to_border_black,                        // clamp_to_border_black
			    src_samplers,                                 // src_samplers
			    src_image_views,                              // src_image_views
			    ubo_data,                                     // ubo_data
			    &cur_image);                                  // out_cur_image
		} break;
		default:
			// Should not get here!
			assert(false);
			VK_ERROR(render->r->vk, "Should not get here!");
			continue;
		}

		// Shared with shader source, no enums there.
		uint32_t cs_layer_type = xrt_layer_to_cs_layer_type(data);

		// Context should always have a layer after it.
		assert((cs_layer_type != LAYER_COMP_TYPE_CONTEXT || cur_layer < (layer_count - 1)) &&
		       "Context should always have a layer after it.");

		// Inset should always have a layer before it.
		assert((cs_layer_type != LAYER_COMP_TYPE_INSET || cur_layer >= 1) &&
		       "Inset should always have a layer before it.");

		ubo_data->layers[cur_layer].layer_data.layer_type = cs_layer_type;
		ubo_data->layers[cur_layer].layer_data.unpremultiplied_alpha = is_layer_unpremultiplied(data);
		ubo_data->layers[cur_layer].layer_data.inverted_alpha = is_layer_alpha_inverted(data);
		struct render_advanced_blend_info blend = {0};
		apply_advanced_blend_from_layer(data, &ubo_data->layers[cur_layer].layer_data.advanced_blending,
		                                &blend);
		ubo_data->layers[cur_layer].image_info.blend_factors = pack_advanced_blend(&blend);
		apply_bias_and_scale_from_layer(data, &ubo_data->layers[cur_layer].color_scale,
		                                &ubo_data->layers[cur_layer].color_bias);

		// Finally okay to increment the current layer.
		cur_layer++;
	}

	// Set the number of layers.
	ubo_data->layer_count.value = cur_layer;

	for (uint32_t i = cur_layer; i < RENDER_MAX_LAYERS; i++) {
		ubo_data->layers[i].layer_data.layer_type = LAYER_COMP_TYPE_NOOP; // Explicit no-op.
	}

	//! @todo: If Vulkan 1.2, use VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT and skip this
	while (cur_image < render->r->compute.layer.image_array_size) {
		src_samplers[cur_image] = clamp_to_edge;
		src_image_views[cur_image] = render->r->mock.color.image_view;
		cur_image++;
	}

	VkDescriptorSet descriptor_set = render->layer_descriptor_sets[view_index];

	render_compute_layers(     //
	    render,                //
	    descriptor_set,        //
	    ubo->buffer,           //
	    foveation_ubo->buffer, //
	    src_samplers,          //
	    src_image_views,       //
	    cur_image,             //
	    target_image_view,     //
	    target_view,           //
	    do_timewarp,           //
	    render->r->compute.layer.common_layers_enabled && render_layer_common_eligible(ubo_data, foveation_data));
}

void
comp_render_cs_layers(struct render_compute *render,
                      const struct comp_layer *layers,
                      const uint32_t layer_count,
                      const struct comp_render_dispatch_data *d,
                      VkImageLayout transition_to)
{
	cmd_barrier_view_squash_images(            //
	    render->r->vk,                         //
	    d,                                     //
	    render->r->cmd,                        // cmd
	    0,                                     // src_access_mask
	    VK_ACCESS_SHADER_WRITE_BIT,            // dst_access_mask
	    VK_IMAGE_LAYOUT_UNDEFINED,             // transition_from
	    VK_IMAGE_LAYOUT_GENERAL,               // transition_to
	    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,    // src_stage_mask
	    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT); // dst_stage_mask

	for (uint32_t view_index = 0; view_index < d->squash_view_count; view_index++) {
		const struct comp_render_view_data *view = &d->views[view_index];

		comp_render_cs_layer(                //
		    render,                          //
		    view_index,                      //
		    layers,                          //
		    layer_count,                     //
		    &view->pre_transform,            //
		    &view->world_pose_scanout_begin, //
		    &view->world_pose_scanout_end,   //
		    &view->eye_pose,                 //
		    view->squash.image,              //
		    view->squash.cs.storage_view,    //
		    &view->squash.viewport_data,     //
		    d->do_timewarp);                 //
	}

	cmd_barrier_view_squash_images(            //
	    render->r->vk,                         //
	    d,                                     //
	    render->r->cmd,                        // cmd
	    VK_ACCESS_SHADER_WRITE_BIT,            // src_access_mask
	    VK_ACCESS_MEMORY_READ_BIT,             // dst_access_mask
	    VK_IMAGE_LAYOUT_GENERAL,               // transition_from
	    transition_to,                         //
	    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,  // src_stage_mask
	    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT); // dst_stage_mask
}

static void
crc_pass_timestamp(struct render_compute *render, uint32_t query)
{
	if (render->r->gpu_pass_timing) {
		render->r->vk->vkCmdWriteTimestamp(render->r->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
		                                   render->r->query_pool, query);
	}
}

void
comp_render_cs_dispatch(struct render_compute *render,
                        const struct comp_layer *layers,
                        const uint32_t layer_count,
                        const struct comp_render_dispatch_data *d)
{
	if (!d->target.initialized) {
		VK_ERROR(render->r->vk, "Target hasn't been initialized, not rendering anything.");
		assert(d->target.initialized);
		return;
	}

	// Convenience.
	bool fast_path = d->fast_path;

	// Only used if fast_path is true.
	const struct comp_layer *layer = &layers[0];

	// Consistency check.
	assert(!fast_path || layer_count >= 1);

	// We want to read from the images afterwards.
	VkImageLayout transition_to = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	// Empty composition brackets on the fast/clear paths keep every query ready.
	crc_pass_timestamp(render, 2);
	render->r->gpu_pass_path = 0;
	if (fast_path && (layer->data.type == XRT_LAYER_PROJECTION || layer->data.type == XRT_LAYER_PROJECTION_DEPTH)) {
		render->r->gpu_pass_path = 1;
	}
	// The compositor only sets fast_path with two layers for an eligible quad-view pair.
	const bool quad_fast_path = fast_path && layer_count == 2;
	if (render->r->gpu_pass_path == 1 || layer_count == 0) {
		crc_pass_timestamp(render, 3);
		crc_pass_timestamp(render, 4);
	}

	if (quad_fast_path) {
		crc_distortion_quad_fast_path(render, d, &layers[0], &layers[1]);

	} else if (fast_path && layer->data.type == XRT_LAYER_PROJECTION) {
		// Fast path.
		const struct xrt_layer_projection_data *proj = &layer->data.proj;
		const struct xrt_layer_projection_view_data *vds[XRT_MAX_VIEWS];
		for (uint32_t view = 0; view < d->target.view_count; ++view) {
			vds[view] = &proj->v[view];
		}
		crc_distortion_fast_path( //
		    render,               //
		    d,                    //
		    layer,                //
		    vds);                 //

	} else if (fast_path && layer->data.type == XRT_LAYER_PROJECTION_DEPTH) {
		// Fast path.
		const struct xrt_layer_projection_depth_data *depth = &layer->data.depth;
		const struct xrt_layer_projection_view_data *vds[XRT_MAX_VIEWS];
		for (uint32_t view = 0; view < d->target.view_count; ++view) {
			vds[view] = &depth->v[view];
		}
		crc_distortion_fast_path( //
		    render,               //
		    d,                    //
		    layer,                //
		    vds);                 //

	} else if (layer_count > 0) {
		render->r->gpu_pass_path = 2;
		// Compute layer squasher
		if (fast_path) {
			U_LOG_W("Wanted fast path but no projection layer, falling back to layer squasher.");
		}

		/*
		 * Layer squashing.
		 */
		comp_render_cs_layers( //
		    render,            //
		    layers,            //
		    layer_count,       //
		    d,                 //
		    transition_to);    //
		crc_pass_timestamp(render, 3);
		crc_pass_timestamp(render, 4);

		/*
		 * Distortion.
		 */
		crc_distortion_after_squash( //
		    render,                  //
		    d);                      //

	} else {
		// Just clear the screen
		crc_clear_output( //
		    render,       //
		    d);           //
	}
	crc_pass_timestamp(render, 5);
}
