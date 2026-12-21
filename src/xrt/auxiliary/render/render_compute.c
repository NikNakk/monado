// Copyright 2019-2023, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The compositor compute based rendering code.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup aux_render
 */

#include "math/m_api.h"
#include "math/m_matrix_4x4_f64.h"

#include "util/u_debug.h"

#include "vk/vk_mini_helpers.h"

#include "render/render_interface.h"

#include <stdio.h>


#ifdef XRT_OS_OSX
DEBUG_GET_ONCE_BOOL_OPTION(log_timewarp_inputs, "XRT_COMPOSITOR_LOG_TIMEWARP_INPUTS", false)
#endif
DEBUG_GET_ONCE_BOOL_OPTION(force_timewarp_identity, "XRT_COMPOSITOR_FORCE_TIMEWARP_IDENTITY", false)
DEBUG_GET_ONCE_BOOL_OPTION(force_timewarp_pretransform_identity,
                           "XRT_COMPOSITOR_FORCE_TIMEWARP_PRETRANSFORM_IDENTITY",
                           false)
/*
 * Depth-aware reprojection is opt-in: without a working disocclusion fill it
 * shows silhouettes, trails and holes. Depth layers are still accepted and
 * reprojected as ordinary rotation-only projection layers.
 */
DEBUG_GET_ONCE_BOOL_OPTION(depth_reprojection, "XRT_COMPOSITOR_DEPTH_REPROJECTION", false)

/*
 *
 * Helper functions.
 *
 */

/*!
 * Get the @ref vk_bundle from @ref render_compute.
 */
static inline struct vk_bundle *
vk_from_render(struct render_compute *render)
{
	return render->r->vk;
}

static uint32_t
uint_divide_and_round_up(uint32_t a, uint32_t b)
{
	return (a + (b - 1)) / b;
}

static void
calc_dispatch_dims_1_view(const struct render_viewport_data views, uint32_t *out_w, uint32_t *out_h)
{
	// Power of two divide and round up.
	uint32_t w = uint_divide_and_round_up(views.w, 8);
	uint32_t h = uint_divide_and_round_up(views.h, 8);

	*out_w = w;
	*out_h = h;
}

/*
 * For dispatching compute to the view, calculate the number of groups.
 */
static void
calc_dispatch_dims_views(const struct render_viewport_data views[XRT_MAX_VIEWS],
                         uint32_t view_count,
                         uint32_t *out_w,
                         uint32_t *out_h)
{
#define IMAX(a, b) ((a) > (b) ? (a) : (b))
	uint32_t w = 0;
	uint32_t h = 0;
	for (uint32_t i = 0; i < view_count; ++i) {
		w = IMAX(w, views[i].w);
		h = IMAX(h, views[i].h);
	}
#undef IMAX

	// Power of two divide and round up.
	w = uint_divide_and_round_up(w, 8);
	h = uint_divide_and_round_up(h, 8);

	*out_w = w;
	*out_h = h;
}

static struct xrt_normalized_rect
timewarp_identity_pre_transform(void)
{
	return (struct xrt_normalized_rect){
	    .x = 0.0f,
	    .y = 0.0f,
	    .w = 1.0f,
	    .h = 1.0f,
	};
}

#if defined(XRT_OS_OSX)
static void
maybe_log_timewarp_inputs(uint64_t frame_id,
                          uint32_t eye,
                          const struct xrt_fov *fov,
                          const struct xrt_pose *src_pose,
                          const struct xrt_pose *new_pose,
                          const struct xrt_normalized_rect *pre_transform,
                          const struct xrt_normalized_rect *post_transform,
                          const struct xrt_matrix_4x4 *begin,
                          const struct xrt_matrix_4x4 *end)
{
	if (!debug_get_bool_option_log_timewarp_inputs()) {
		return;
	}

	static uint64_t log_count = 0;
	log_count++;
	if (log_count > 10 && log_count % 120 != 0) {
		return;
	}

	U_LOG_RAW(
	    "atw-input frame=%llu eye=%u fov=(%.5f,%.5f,%.5f,%.5f) "
	    "src-orient=(%.5f,%.5f,%.5f,%.5f) src-pos=(%.5f,%.5f,%.5f) "
	    "new-orient=(%.5f,%.5f,%.5f,%.5f) new-pos=(%.5f,%.5f,%.5f) "
	    "pre=(%.5f,%.5f,%.5f,%.5f) post=(%.5f,%.5f,%.5f,%.5f) "
	    "begin0=(%.5f,%.5f,%.5f,%.5f) begin1=(%.5f,%.5f,%.5f,%.5f) "
	    "end0=(%.5f,%.5f,%.5f,%.5f) end1=(%.5f,%.5f,%.5f,%.5f)",
	    (unsigned long long)frame_id, eye, fov->angle_left, fov->angle_right, fov->angle_up, fov->angle_down,
	    src_pose->orientation.x, src_pose->orientation.y, src_pose->orientation.z, src_pose->orientation.w,
	    src_pose->position.x, src_pose->position.y, src_pose->position.z, new_pose->orientation.x,
	    new_pose->orientation.y, new_pose->orientation.z, new_pose->orientation.w, new_pose->position.x,
	    new_pose->position.y, new_pose->position.z, pre_transform->x, pre_transform->y, pre_transform->w,
	    pre_transform->h, post_transform->x, post_transform->y, post_transform->w, post_transform->h, begin->v[0],
	    begin->v[1], begin->v[2], begin->v[3], begin->v[4], begin->v[5], begin->v[6], begin->v[7], end->v[0],
	    end->v[1], end->v[2], end->v[3], end->v[4], end->v[5], end->v[6], end->v[7]);
}
#endif // XRT_OS_OSX


/*
 *
 * Vulkan helpers.
 *
 */

XRT_MAYBE_UNUSED static void
update_compute_layer_descriptor_set(struct vk_bundle *vk,
                                    uint32_t src_binding,
                                    VkSampler src_samplers[RENDER_MAX_IMAGES_SIZE],
                                    VkImageView src_image_views[RENDER_MAX_IMAGES_SIZE],
                                    uint32_t image_count,
                                    uint32_t target_binding,
                                    VkImageView target_image_view,
                                    uint32_t ubo_binding,
                                    VkBuffer ubo_buffer,
                                    VkDeviceSize ubo_size,
                                    uint32_t foveation_binding,
                                    VkBuffer foveation_buffer,
                                    VkDescriptorSet descriptor_set)
{
	VkDescriptorImageInfo src_image_info[RENDER_MAX_IMAGES_SIZE];
	for (uint32_t i = 0; i < image_count; i++) {
		src_image_info[i].sampler = src_samplers[i];
		src_image_info[i].imageView = src_image_views[i];
		src_image_info[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	VkDescriptorImageInfo target_image_info = {
	    .imageView = target_image_view,
	    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
	};

	VkDescriptorBufferInfo buffer_info = {
	    .buffer = ubo_buffer,
	    .offset = 0,
	    .range = ubo_size,
	};

	VkDescriptorBufferInfo foveation_buffer_info = {
	    .buffer = foveation_buffer,
	    .offset = 0,
	    .range = VK_WHOLE_SIZE,
	};

	VkWriteDescriptorSet write_descriptor_sets[4] = {
	    {
	        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	        .dstSet = descriptor_set,
	        .dstBinding = src_binding,
	        .descriptorCount = image_count,
	        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	        .pImageInfo = src_image_info,
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	        .dstSet = descriptor_set,
	        .dstBinding = target_binding,
	        .descriptorCount = 1,
	        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
	        .pImageInfo = &target_image_info,
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	        .dstSet = descriptor_set,
	        .dstBinding = ubo_binding,
	        .descriptorCount = 1,
	        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
	        .pBufferInfo = &buffer_info,
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	        .dstSet = descriptor_set,
	        .dstBinding = foveation_binding,
	        .descriptorCount = 1,
	        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
	        .pBufferInfo = &foveation_buffer_info,
	    },
	};

	vk->vkUpdateDescriptorSets(            //
	    vk->device,                        //
	    ARRAY_SIZE(write_descriptor_sets), // descriptorWriteCount
	    write_descriptor_sets,             // pDescriptorWrites
	    0,                                 // descriptorCopyCount
	    NULL);                             // pDescriptorCopies
}

XRT_MAYBE_UNUSED static void
update_compute_shared_descriptor_set(struct vk_bundle *vk,
                                     uint32_t src_binding,
                                     VkSampler src_samplers[2 * XRT_MAX_VIEWS],
                                     VkImageView src_image_views[2 * XRT_MAX_VIEWS],
                                     uint32_t distortion_binding,
                                     VkSampler distortion_samplers[3 * XRT_MAX_VIEWS],
                                     VkImageView distortion_image_views[3 * XRT_MAX_VIEWS],
                                     uint32_t target_binding,
                                     VkImageView target_image_view,
                                     uint32_t ubo_binding,
                                     VkBuffer ubo_buffer,
                                     VkDeviceSize ubo_size,
                                     VkDescriptorSet descriptor_set,
                                     uint32_t view_count)
{
	VkDescriptorImageInfo src_image_info[2 * XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < 2 * view_count; ++i) {
		src_image_info[i].sampler = src_samplers[i];
		src_image_info[i].imageView = src_image_views[i];
		src_image_info[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	VkDescriptorImageInfo distortion_image_info[3 * XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < 3 * view_count; ++i) {
		distortion_image_info[i].sampler = distortion_samplers[i];
		distortion_image_info[i].imageView = distortion_image_views[i];
		distortion_image_info[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	VkDescriptorImageInfo target_image_info = {
	    .imageView = target_image_view,
	    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
	};

	VkDescriptorBufferInfo buffer_info = {
	    .buffer = ubo_buffer,
	    .offset = 0,
	    .range = ubo_size,
	};

	VkWriteDescriptorSet write_descriptor_sets[4] = {
	    {
	        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	        .dstSet = descriptor_set,
	        .dstBinding = src_binding,
	        .descriptorCount = 2 * view_count,
	        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	        .pImageInfo = src_image_info,
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	        .dstSet = descriptor_set,
	        .dstBinding = distortion_binding,
	        .descriptorCount = 3 * view_count,
	        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	        .pImageInfo = distortion_image_info,
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	        .dstSet = descriptor_set,
	        .dstBinding = target_binding,
	        .descriptorCount = 1,
	        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
	        .pImageInfo = &target_image_info,
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	        .dstSet = descriptor_set,
	        .dstBinding = ubo_binding,
	        .descriptorCount = 1,
	        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
	        .pBufferInfo = &buffer_info,
	    },
	};

	vk->vkUpdateDescriptorSets(            //
	    vk->device,                        //
	    ARRAY_SIZE(write_descriptor_sets), // descriptorWriteCount
	    write_descriptor_sets,             // pDescriptorWrites
	    0,                                 // descriptorCopyCount
	    NULL);                             // pDescriptorCopies
}

XRT_MAYBE_UNUSED static void
update_compute_descriptor_set_target(struct vk_bundle *vk,
                                     uint32_t target_binding,
                                     VkImageView target_image_view,
                                     uint32_t ubo_binding,
                                     VkBuffer ubo_buffer,
                                     VkDeviceSize ubo_size,
                                     VkDescriptorSet descriptor_set,
                                     uint32_t view_count)
{
	VkDescriptorImageInfo target_image_info = {
	    .imageView = target_image_view,
	    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
	};

	VkDescriptorBufferInfo buffer_info = {
	    .buffer = ubo_buffer,
	    .offset = 0,
	    .range = ubo_size,
	};

	VkWriteDescriptorSet write_descriptor_sets[2] = {
	    {
	        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	        .dstSet = descriptor_set,
	        .dstBinding = target_binding,
	        .descriptorCount = 1,
	        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
	        .pImageInfo = &target_image_info,
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	        .dstSet = descriptor_set,
	        .dstBinding = ubo_binding,
	        .descriptorCount = 1,
	        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
	        .pBufferInfo = &buffer_info,
	    },
	};

	vk->vkUpdateDescriptorSets(            //
	    vk->device,                        //
	    ARRAY_SIZE(write_descriptor_sets), // descriptorWriteCount
	    write_descriptor_sets,             // pDescriptorWrites
	    0,                                 // descriptorCopyCount
	    NULL);                             // pDescriptorCopies
}

static void
fill_distortion_foveation_data(struct render_compute_distortion_ubo_data *data,
                               const struct xrt_foveation_map_data src_foveation[XRT_MAX_VIEWS],
                               uint32_t view_count)
{
	for (uint32_t eye = 0; eye < view_count; ++eye) {
		const struct xrt_foveation_map_data *map = src_foveation != NULL ? &src_foveation[eye] : NULL;
		const bool enabled =
		    map != NULL && map->enabled != 0 && map->boundary_count == XRT_FOVEATION_MAP_BOUNDARY_COUNT;
		data->foveation[eye].value = enabled ? 1u : 0u;
		data->foveation[eye].boundary_count = enabled ? map->boundary_count : 0u;

		for (uint32_t packed = 0; packed < RENDER_FOVEATION_BOUNDARY_VEC4_COUNT; ++packed) {
			const uint32_t dst = eye * RENDER_FOVEATION_BOUNDARY_VEC4_COUNT + packed;
			for (uint32_t lane = 0; lane < 4; ++lane) {
				const uint32_t index = packed * 4 + lane;
				data->foveation_x[dst].v[lane] =
				    enabled && index < XRT_FOVEATION_MAP_BOUNDARY_COUNT ? map->x[index] : 0.0f;
				data->foveation_y[dst].v[lane] =
				    enabled && index < XRT_FOVEATION_MAP_BOUNDARY_COUNT ? map->y[index] : 0.0f;
			}
		}
	}
}


static void
dispatch_project_pipeline(struct render_compute *render,
                          VkSampler src_samplers[XRT_MAX_VIEWS],
                          VkImageView src_image_views[XRT_MAX_VIEWS],
                          const struct xrt_normalized_rect src_norm_rects[XRT_MAX_VIEWS],
                          const struct xrt_foveation_map_data src_foveation[XRT_MAX_VIEWS],
                          VkSampler depth_samplers[XRT_MAX_VIEWS],
                          VkImageView depth_image_views[XRT_MAX_VIEWS],
                          VkImage target_image,
                          VkImageView target_image_view,
                          VkImageLayout target_final_layout,
                          const struct render_viewport_data views[XRT_MAX_VIEWS],
                          VkPipeline pipeline,
                          bool inset)
{
	struct vk_bundle *vk = vk_from_render(render);
	struct render_resources *r = render->r;


	/*
	 * UBO
	 */

	struct render_compute_distortion_ubo_data *data =
	    (struct render_compute_distortion_ubo_data *)r->compute.distortion.ubo.mapped;
	for (uint32_t i = 0; i < render->r->view_count; ++i) {
		data->views[i] = views[i];
		data->post_transforms[i] = src_norm_rects[i];
		// With an inset, the depth slots hold the inset images instead.
		data->has_depth[i].has_inset = inset ? 1 : 0;
	}
	fill_distortion_foveation_data(data, src_foveation, render->r->view_count);


	/*
	 * Source, target and distortion images.
	 */

	VkImageSubresourceRange subresource_range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .baseMipLevel = 0,
	    .levelCount = VK_REMAINING_MIP_LEVELS,
	    .baseArrayLayer = 0,
	    .layerCount = VK_REMAINING_ARRAY_LAYERS,
	};

	vk_cmd_image_barrier_gpu_locked( //
	    vk,                          //
	    r->cmd,                      //
	    target_image,                //
	    0,                           //
	    VK_ACCESS_SHADER_WRITE_BIT,  //
	    VK_IMAGE_LAYOUT_UNDEFINED,   //
	    VK_IMAGE_LAYOUT_GENERAL,     //
	    subresource_range);          //

	VkSampler sampler = r->samplers.clamp_to_edge;
	VkSampler distortion_samplers[3 * XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < render->r->view_count; ++i) {
		distortion_samplers[3 * i + 0] = sampler;
		distortion_samplers[3 * i + 1] = sampler;
		distortion_samplers[3 * i + 2] = sampler;
	}

	VkSampler combined_src_samplers[2 * XRT_MAX_VIEWS];
	VkImageView combined_src_image_views[2 * XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < render->r->view_count; ++i) {
		combined_src_samplers[i] = src_samplers[i];
		combined_src_image_views[i] = src_image_views[i];

		// Keep all descriptors valid on the ordinary color-only path. The depth
		// slots are sampled only when has_depth is set in the UBO.
		combined_src_samplers[render->r->view_count + i] =
		    depth_samplers != NULL ? depth_samplers[i] : src_samplers[i];
		combined_src_image_views[render->r->view_count + i] =
		    depth_image_views != NULL ? depth_image_views[i] : src_image_views[i];
	}

	update_compute_shared_descriptor_set( //
	    vk,                               //
	    r->compute.src_binding,           //
	    combined_src_samplers,            //
	    combined_src_image_views,         //
	    r->compute.distortion_binding,    //
	    distortion_samplers,              //
	    r->distortion.image_views,        //
	    r->compute.target_binding,        //
	    target_image_view,                //
	    r->compute.ubo_binding,           //
	    r->compute.distortion.ubo.buffer, //
	    VK_WHOLE_SIZE,                    //
	    render->shared_descriptor_set,    //
	    render->r->view_count);           //

	vk->vkCmdBindPipeline(              //
	    r->cmd,                         //
	    VK_PIPELINE_BIND_POINT_COMPUTE, // pipelineBindPoint
	    pipeline);                      // pipeline

	vk->vkCmdBindDescriptorSets(               //
	    r->cmd,                                //
	    VK_PIPELINE_BIND_POINT_COMPUTE,        // pipelineBindPoint
	    r->compute.distortion.pipeline_layout, // layout
	    0,                                     // firstSet
	    1,                                     // descriptorSetCount
	    &render->shared_descriptor_set,        // pDescriptorSets
	    0,                                     // dynamicOffsetCount
	    NULL);                                 // pDynamicOffsets


	uint32_t w = 0, h = 0;
	calc_dispatch_dims_views(views, render->r->view_count, &w, &h);
	assert(w != 0 && h != 0);

	vk->vkCmdDispatch(  //
	    r->cmd,         //
	    w,              // groupCountX
	    h,              // groupCountY
	    r->view_count); // groupCountZ

#ifdef XRT_OS_OSX
	{
		struct render_buffer *buffer = &r->apple_target_debug.buffer;
		if (buffer->buffer != VK_NULL_HANDLE &&
		    render_debug_sample_format_supported(r->apple_target_debug.format)) {
			uint32_t target_width = 0;
			uint32_t target_height = 0;
			for (uint32_t i = 0; i < render->r->view_count; ++i) {
				target_width =
				    target_width > views[i].x + views[i].w ? target_width : views[i].x + views[i].w;
				target_height =
				    target_height > views[i].y + views[i].h ? target_height : views[i].y + views[i].h;
			}

			if (target_width > 0 && target_height > 0) {
				const uint32_t max_x = target_width - 1;
				const uint32_t max_y = target_height - 1;
				const int32_t quarter_x =
				    (int32_t)(target_width / 4 < max_x ? target_width / 4 : max_x);
				const int32_t center_x = (int32_t)(target_width / 2 < max_x ? target_width / 2 : max_x);
				const int32_t right_x =
				    (int32_t)(((target_width * 3) / 4) < max_x ? (target_width * 3) / 4 : max_x);
				const int32_t sample_y =
				    (int32_t)(target_height / 2 < max_y ? target_height / 2 : max_y);
				const VkImageSubresourceRange target_subresource_range = {
				    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				    .baseMipLevel = 0,
				    .levelCount = 1,
				    .baseArrayLayer = 0,
				    .layerCount = 1,
				};
				const VkBufferImageCopy copies[3] = {
				    {
				        .bufferOffset = 0,
				        .imageSubresource =
				            {
				                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				                .mipLevel = 0,
				                .baseArrayLayer = 0,
				                .layerCount = 1,
				            },
				        .imageOffset = {.x = quarter_x, .y = sample_y, .z = 0},
				        .imageExtent = {.width = 1, .height = 1, .depth = 1},
				    },
				    {
				        .bufferOffset = 4,
				        .imageSubresource =
				            {
				                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				                .mipLevel = 0,
				                .baseArrayLayer = 0,
				                .layerCount = 1,
				            },
				        .imageOffset = {.x = center_x, .y = sample_y, .z = 0},
				        .imageExtent = {.width = 1, .height = 1, .depth = 1},
				    },
				    {
				        .bufferOffset = 8,
				        .imageSubresource =
				            {
				                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				                .mipLevel = 0,
				                .baseArrayLayer = 0,
				                .layerCount = 1,
				            },
				        .imageOffset = {.x = right_x, .y = sample_y, .z = 0},
				        .imageExtent = {.width = 1, .height = 1, .depth = 1},
				    },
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

				vk_cmd_image_barrier_gpu_locked(          //
				    vk,                                   //
				    r->cmd,                               //
				    target_image,                         //
				    VK_ACCESS_SHADER_WRITE_BIT,           //
				    VK_ACCESS_TRANSFER_READ_BIT,          //
				    VK_IMAGE_LAYOUT_GENERAL,              //
				    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, //
				    target_subresource_range);            //

				vk->vkCmdCopyImageToBuffer( //
				    r->cmd,                 //
				    target_image,           //
				    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer->buffer, ARRAY_SIZE(copies), copies);

				vk->vkCmdPipelineBarrier( //
				    r->cmd,               //
				    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1,
				    &buffer_barrier, 0, NULL);

				vk_cmd_image_barrier_gpu_locked( //
				    vk,                          //
				    r->cmd,                      //
				    target_image,                //
				    VK_ACCESS_TRANSFER_READ_BIT, //
				    VK_ACCESS_MEMORY_READ_BIT,   //
				    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				    target_final_layout,       //
				    target_subresource_range); //

				r->apple_target_debug.pending = true;
				return; // Sampling already transitioned to the requested final layout.
			}
		}
	}
	/*
	 * Metal consumes this shared image outside the Vulkan pipeline. Keep the
	 * full GPU memory dependency that the diagnostic transfer path provided:
	 * TOP_OF_PIPE has no memory accesses and cannot make shader writes visible
	 * to that consumer. The shared event orders completion, while this barrier
	 * makes the image writes available before it is signalled.
	 */
	vk_cmd_image_barrier_gpu_locked(vk, r->cmd, target_image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
	                                VK_IMAGE_LAYOUT_GENERAL, target_final_layout, subresource_range);
#else
	VkImageMemoryBarrier memoryBarrier = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
	    .newLayout = target_final_layout,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = target_image,
	    .subresourceRange = subresource_range,
	};

	vk->vkCmdPipelineBarrier(                 //
	    r->cmd,                               //
	    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, //
	    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,    //
	    0,                                    //
	    0,                                    //
	    NULL,                                 //
	    0,                                    //
	    NULL,                                 //
	    1,                                    //
	    &memoryBarrier);                      //
#endif
}


/*
 *
 * 'Exported' functions.
 *
 */

bool
render_compute_init(struct render_compute *render, struct render_resources *r)
{
	VkResult ret;

	assert(render->r == NULL);

	if (!render_resources_ensure_compute(r)) {
		return false;
	}

	struct vk_bundle *vk = r->vk;
	render->r = r;

	for (uint32_t i = 0; i < RENDER_MAX_LAYER_RUNS_COUNT(r); i++) {
		ret = vk_create_descriptor_set(             //
		    vk,                                     // vk_bundle
		    r->compute.descriptor_pool,             // descriptor_pool
		    r->compute.layer.descriptor_set_layout, // descriptor_set_layout
		    &render->layer_descriptor_sets[i]);     // descriptor_set
		VK_CHK_WITH_RET(ret, "vk_create_descriptor_set", false);

		VK_NAME_DESCRIPTOR_SET(vk, render->layer_descriptor_sets[i], "render_compute layer descriptor set");
	}

	ret = vk_create_descriptor_set(                  //
	    vk,                                          // vk_bundle
	    r->compute.descriptor_pool,                  // descriptor_pool
	    r->compute.distortion.descriptor_set_layout, // descriptor_set_layout
	    &render->shared_descriptor_set);             // descriptor_set
	VK_CHK_WITH_RET(ret, "vk_create_descriptor_set", false);

	VK_NAME_DESCRIPTOR_SET(vk, render->shared_descriptor_set, "render_compute shared descriptor set");

	return true;
}

bool
render_compute_begin(struct render_compute *render)
{
	VkResult ret;
	struct vk_bundle *vk = vk_from_render(render);

	ret = vk->vkResetCommandPool(vk->device, render->r->cmd_pool, 0);
	VK_CHK_WITH_RET(ret, "vkResetCommandPool", false);

	VkCommandBufferBeginInfo begin_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};

	ret = vk->vkBeginCommandBuffer( //
	    render->r->cmd,             //
	    &begin_info);               //
	VK_CHK_WITH_RET(ret, "vkBeginCommandBuffer", false);

	render->r->gpu_mesh_mode = 0;
	render->r->gpu_mesh_reused = false;
	render->r->gpu_mesh_scale = 0.0f;
	vk->vkCmdResetQueryPool(                 //
	    render->r->cmd,                      //
	    render->r->query_pool,               //
	    0,                                   // firstQuery
	    render->r->gpu_pass_timing ? 9 : 2); // queryCount

	vk->vkCmdWriteTimestamp(               //
	    render->r->cmd,                    //
	    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, // pipelineStage
	    render->r->query_pool,             //
	    0);                                // query

	return true;
}

bool
render_compute_end(struct render_compute *render)
{
	struct vk_bundle *vk = vk_from_render(render);
	VkResult ret;

	vk->vkCmdWriteTimestamp(                  //
	    render->r->cmd,                       //
	    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, // pipelineStage
	    render->r->query_pool,                //
	    1);                                   // query

	ret = vk->vkEndCommandBuffer(render->r->cmd);
	VK_CHK_WITH_RET(ret, "vkEndCommandBuffer", false);

	return true;
}

void
render_compute_fini(struct render_compute *render)
{
	assert(render->r != NULL);

	struct vk_bundle *vk = vk_from_render(render);

	// Reclaimed by vkResetDescriptorPool.
	render->shared_descriptor_set = VK_NULL_HANDLE;
	for (uint32_t i = 0; i < ARRAY_SIZE(render->layer_descriptor_sets); i++) {
		render->layer_descriptor_sets[i] = VK_NULL_HANDLE;
	}

	vk->vkResetDescriptorPool(vk->device, render->r->compute.descriptor_pool, 0);

	render->r = NULL;
}

void
render_compute_layers(struct render_compute *render,
                      VkDescriptorSet descriptor_set,
                      VkBuffer ubo,
                      VkBuffer foveation_ubo,
                      VkSampler src_samplers[RENDER_MAX_IMAGES_SIZE],
                      VkImageView src_image_views[RENDER_MAX_IMAGES_SIZE],
                      uint32_t num_srcs,
                      VkImageView target_image_view,
                      const struct render_viewport_data *view,
                      bool do_timewarp,
                      bool common_layers)
{
	assert(render->r != NULL);

	struct vk_bundle *vk = vk_from_render(render);
	struct render_resources *r = render->r;


	/*
	 * Source, target and distortion images.
	 */

	update_compute_layer_descriptor_set(    //
	    vk,                                 //
	    r->compute.src_binding,             //
	    src_samplers,                       //
	    src_image_views,                    //
	    num_srcs,                           //
	    r->compute.target_binding,          //
	    target_image_view,                  //
	    r->compute.ubo_binding,             //
	    ubo,                                //
	    VK_WHOLE_SIZE,                      //
	    r->compute.layer_foveation_binding, //
	    foveation_ubo,                      //
	    descriptor_set);                    //

	VkPipeline pipeline = do_timewarp ? r->compute.layer.timewarp_pipeline : r->compute.layer.non_timewarp_pipeline;
	if (r->compute.layer.common_layers_enabled && common_layers) {
		if (!r->compute.layer.common_layers_logged) {
			VK_INFO(vk, "First common-layer compute dispatch selected");
			r->compute.layer.common_layers_logged = true;
		}
		pipeline = do_timewarp ? r->compute.layer.common_timewarp_pipeline
		                       : r->compute.layer.common_non_timewarp_pipeline;
	}
	vk->vkCmdBindPipeline(              //
	    render->r->cmd,                 //
	    VK_PIPELINE_BIND_POINT_COMPUTE, // pipelineBindPoint
	    pipeline);                      // pipeline

	vk->vkCmdBindDescriptorSets(          //
	    r->cmd,                           //
	    VK_PIPELINE_BIND_POINT_COMPUTE,   // pipelineBindPoint
	    r->compute.layer.pipeline_layout, // layout
	    0,                                // firstSet
	    1,                                // descriptorSetCount
	    &descriptor_set,                  // pDescriptorSets
	    0,                                // dynamicOffsetCount
	    NULL);                            // pDynamicOffsets


	uint32_t w = 0, h = 0;
	calc_dispatch_dims_1_view(*view, &w, &h);
	assert(w != 0 && h != 0);

	vk->vkCmdDispatch( //
	    r->cmd,        //
	    w,             // groupCountX
	    h,             // groupCountY
	    1);            // groupCountZ
}

void
render_compute_projection_timewarp(struct render_compute *render,
                                   VkSampler src_samplers[XRT_MAX_VIEWS],
                                   VkImageView src_image_views[XRT_MAX_VIEWS],
                                   const struct xrt_normalized_rect src_norm_rects[XRT_MAX_VIEWS],
                                   const struct xrt_foveation_map_data src_foveation[XRT_MAX_VIEWS],
                                   const struct xrt_pose src_poses[XRT_MAX_VIEWS],
                                   const struct xrt_fov src_fovs[XRT_MAX_VIEWS],
                                   const struct xrt_pose new_poses_scanout_begin[XRT_MAX_VIEWS],
                                   const struct xrt_pose new_poses_scanout_end[XRT_MAX_VIEWS],
                                   VkImage target_image,
                                   VkImageView target_image_view,
                                   VkImageLayout target_final_layout,
                                   const struct render_viewport_data views[XRT_MAX_VIEWS])
{
	assert(render->r != NULL);
	struct render_resources *r = render->r;


	/*
	 * UBO
	 */

	struct xrt_matrix_4x4 time_warp_matrix_scanout_begin[XRT_MAX_VIEWS];
	struct xrt_matrix_4x4 time_warp_matrix_scanout_end[XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < render->r->view_count; ++i) {
		render_calc_time_warp_matrix(            //
		    &src_poses[i],                       //
		    &src_fovs[i],                        //
		    &new_poses_scanout_begin[i],         //
		    &time_warp_matrix_scanout_begin[i]); //

		render_calc_time_warp_matrix(          //
		    &src_poses[i],                     //
		    &src_fovs[i],                      //
		    &new_poses_scanout_end[i],         //
		    &time_warp_matrix_scanout_end[i]); //
	}

	const bool force_timewarp_identity = debug_get_bool_option_force_timewarp_identity();
	const bool force_timewarp_pretransform_identity = debug_get_bool_option_force_timewarp_pretransform_identity();
	const struct xrt_normalized_rect identity_pre_transform = timewarp_identity_pre_transform();
	struct render_compute_distortion_ubo_data *data =
	    (struct render_compute_distortion_ubo_data *)r->compute.distortion.ubo.mapped;
	for (uint32_t i = 0; i < render->r->view_count; ++i) {
		if (force_timewarp_identity) {
			math_matrix_4x4_identity(&time_warp_matrix_scanout_begin[i]);
			math_matrix_4x4_identity(&time_warp_matrix_scanout_end[i]);
		}

		data->views[i] = views[i];
		data->has_depth[i].value = 0;
		data->pre_transforms[i] =
		    force_timewarp_pretransform_identity ? identity_pre_transform : r->distortion.uv_to_tanangle[i];
		data->transform_timewarp_scanout_begin[i] = time_warp_matrix_scanout_begin[i];
		data->transform_timewarp_scanout_end[i] = time_warp_matrix_scanout_end[i];
		data->post_transforms[i] = src_norm_rects[i];

#ifdef XRT_OS_OSX
		maybe_log_timewarp_inputs(r->apple_target_debug.frame_id, i, &src_fovs[i], &src_poses[i],
		                          &new_poses_scanout_begin[i], &data->pre_transforms[i],
		                          &data->post_transforms[i], &data->transform_timewarp_scanout_begin[i],
		                          &data->transform_timewarp_scanout_end[i]);
#endif
	}

	dispatch_project_pipeline(render, src_samplers, src_image_views, src_norm_rects, src_foveation, NULL, NULL,
	                          target_image, target_image_view, target_final_layout, views,
	                          r->compute.distortion.timewarp_pipeline, false);
}


static inline struct xrt_vec3
calc_new_origin_in_source_view(const struct xrt_pose *source_pose, const struct xrt_pose *new_pose)
{
	struct xrt_pose world_to_source;
	math_pose_invert(source_pose, &world_to_source);

	struct xrt_vec3 origin;
	math_pose_transform_point(&world_to_source, &new_pose->position, &origin);
	return origin;
}

bool
render_compute_depth_reprojection_enabled(void)
{
	return debug_get_bool_option_depth_reprojection();
}

void
render_compute_projection_timewarp_depth(struct render_compute *render,
                                         VkSampler src_samplers[XRT_MAX_VIEWS],
                                         VkImageView src_image_views[XRT_MAX_VIEWS],
                                         const struct xrt_normalized_rect src_rects[XRT_MAX_VIEWS],
                                         VkSampler depth_samplers[XRT_MAX_VIEWS],
                                         VkImageView depth_image_views[XRT_MAX_VIEWS],
                                         const struct xrt_normalized_rect depth_rects[XRT_MAX_VIEWS],
                                         const struct xrt_layer_depth_data depth_data[XRT_MAX_VIEWS],
                                         const struct xrt_pose src_poses[XRT_MAX_VIEWS],
                                         const struct xrt_fov src_fovs[XRT_MAX_VIEWS],
                                         const struct xrt_pose new_poses_scanout_begin[XRT_MAX_VIEWS],
                                         const struct xrt_pose new_poses_scanout_end[XRT_MAX_VIEWS],
                                         VkImage target_image,
                                         VkImageView target_image_view,
                                         VkImageLayout target_final_layout,
                                         const struct render_viewport_data views[XRT_MAX_VIEWS])
{
	assert(render->r != NULL);
	struct render_resources *r = render->r;

	if (!debug_get_bool_option_depth_reprojection()) {
		render_compute_projection_timewarp(render, src_samplers, src_image_views, src_rects, NULL, src_poses,
		                                   src_fovs, new_poses_scanout_begin, new_poses_scanout_end,
		                                   target_image, target_image_view, target_final_layout, views);
		return;
	}

	struct xrt_matrix_4x4 time_warp_matrix_scanout_begin[XRT_MAX_VIEWS];
	struct xrt_matrix_4x4 time_warp_matrix_scanout_end[XRT_MAX_VIEWS];

	struct render_compute_distortion_ubo_data *data =
	    (struct render_compute_distortion_ubo_data *)r->compute.distortion.ubo.mapped;

	for (uint32_t i = 0; i < render->r->view_count; ++i) {
		render_calc_time_warp_matrix(&src_poses[i], &src_fovs[i], &new_poses_scanout_begin[i],
		                             &time_warp_matrix_scanout_begin[i]);
		render_calc_time_warp_matrix(&src_poses[i], &src_fovs[i], &new_poses_scanout_end[i],
		                             &time_warp_matrix_scanout_end[i]);

		data->views[i] = views[i];
		data->pre_transforms[i] = r->distortion.uv_to_tanangle[i];
		data->post_transforms[i] = src_rects[i];
		data->transform_timewarp_scanout_begin[i] = time_warp_matrix_scanout_begin[i];
		data->transform_timewarp_scanout_end[i] = time_warp_matrix_scanout_end[i];

		data->depth_post_transforms[i] = depth_rects[i];
		render_calc_uv_to_tangent_lengths_rect(&src_fovs[i], &data->source_uv_to_tanangle[i]);
		data->projection_depth[i].min_depth = depth_data[i].min_depth;
		data->projection_depth[i].max_depth = depth_data[i].max_depth;
		data->projection_depth[i].near_z = depth_data[i].near_z;
		data->projection_depth[i].far_z = depth_data[i].far_z;
		data->new_origin_in_source_view_scanout_begin[i].val =
		    calc_new_origin_in_source_view(&src_poses[i], &new_poses_scanout_begin[i]);
		data->new_origin_in_source_view_scanout_begin[i].padding = 0.0f;
		data->new_origin_in_source_view_scanout_end[i].val =
		    calc_new_origin_in_source_view(&src_poses[i], &new_poses_scanout_end[i]);
		data->new_origin_in_source_view_scanout_end[i].padding = 0.0f;
		data->has_depth[i].value = 1;

#ifdef XRT_OS_OSX
		maybe_log_timewarp_inputs(r->apple_target_debug.frame_id, i, &src_fovs[i], &src_poses[i],
		                          &new_poses_scanout_begin[i], &data->pre_transforms[i],
		                          &data->post_transforms[i], &data->transform_timewarp_scanout_begin[i],
		                          &data->transform_timewarp_scanout_end[i]);
#endif
	}

	dispatch_project_pipeline(render, src_samplers, src_image_views, src_rects, NULL, depth_samplers,
	                          depth_image_views, target_image, target_image_view, target_final_layout, views,
	                          r->compute.distortion.timewarp_pipeline, false);
}


/*
 * This function is intended to be used on content already timewarped to new_poses_scanout_begin.
 * It performs only the timewarp nesscary to compensate for the time delta between the start and end of
 * scanout.
 */
void
render_compute_projection_scanout_compensation(struct render_compute *render,
                                               VkSampler src_samplers[XRT_MAX_VIEWS],
                                               VkImageView src_image_views[XRT_MAX_VIEWS],
                                               const struct xrt_normalized_rect src_rects[XRT_MAX_VIEWS],
                                               const struct xrt_foveation_map_data src_foveation[XRT_MAX_VIEWS],
                                               const struct xrt_fov src_fovs[XRT_MAX_VIEWS],
                                               const struct xrt_pose new_poses_scanout_begin[XRT_MAX_VIEWS],
                                               const struct xrt_pose new_poses_scanout_end[XRT_MAX_VIEWS],
                                               VkImage target_image,
                                               VkImageView target_image_view,
                                               VkImageLayout target_final_layout,
                                               const struct render_viewport_data views[XRT_MAX_VIEWS])
{
	assert(render->r != NULL);
	struct render_resources *r = render->r;


	/*
	 * UBO
	 */

	struct xrt_matrix_4x4 time_warp_matrix_scanout_begin[XRT_MAX_VIEWS];
	struct xrt_matrix_4x4 time_warp_matrix_scanout_end[XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < render->r->view_count; ++i) {
		render_calc_time_warp_projection(&src_fovs[i], &time_warp_matrix_scanout_begin[i]);

		render_calc_time_warp_matrix(          //
		    &new_poses_scanout_begin[i],       //
		    &src_fovs[i],                      //
		    &new_poses_scanout_end[i],         //
		    &time_warp_matrix_scanout_end[i]); //
	}

	const bool force_timewarp_identity = debug_get_bool_option_force_timewarp_identity();
	const bool force_timewarp_pretransform_identity = debug_get_bool_option_force_timewarp_pretransform_identity();
	const struct xrt_normalized_rect identity_pre_transform = timewarp_identity_pre_transform();
	struct render_compute_distortion_ubo_data *data =
	    (struct render_compute_distortion_ubo_data *)r->compute.distortion.ubo.mapped;
	for (uint32_t i = 0; i < render->r->view_count; ++i) {
		if (force_timewarp_identity) {
			math_matrix_4x4_identity(&time_warp_matrix_scanout_begin[i]);
			math_matrix_4x4_identity(&time_warp_matrix_scanout_end[i]);
		}

		data->views[i] = views[i];
		data->has_depth[i].value = 0;
		data->pre_transforms[i] =
		    force_timewarp_pretransform_identity ? identity_pre_transform : r->distortion.uv_to_tanangle[i];
		data->transform_timewarp_scanout_begin[i] = time_warp_matrix_scanout_begin[i];
		data->transform_timewarp_scanout_end[i] = time_warp_matrix_scanout_end[i];
		data->post_transforms[i] = src_rects[i];

#ifdef XRT_OS_OSX
		maybe_log_timewarp_inputs(r->apple_target_debug.frame_id, i, &src_fovs[i], &new_poses_scanout_begin[i],
		                          &new_poses_scanout_end[i], &data->pre_transforms[i],
		                          &data->post_transforms[i], &data->transform_timewarp_scanout_begin[i],
		                          &data->transform_timewarp_scanout_end[i]);
#endif
	}

	dispatch_project_pipeline(render, src_samplers, src_image_views, src_rects, src_foveation, NULL, NULL,
	                          target_image, target_image_view, target_final_layout, views,
	                          r->compute.distortion.timewarp_pipeline, false);
}

void
render_compute_projection_no_timewarp(struct render_compute *render,
                                      VkSampler src_samplers[XRT_MAX_VIEWS],
                                      VkImageView src_image_views[XRT_MAX_VIEWS],
                                      const struct xrt_normalized_rect src_rects[XRT_MAX_VIEWS],
                                      const struct xrt_foveation_map_data src_foveation[XRT_MAX_VIEWS],
                                      VkImage target_image,
                                      VkImageView target_image_view,
                                      VkImageLayout target_final_layout,
                                      const struct render_viewport_data views[XRT_MAX_VIEWS])
{
	assert(render->r != NULL);
	struct render_resources *r = render->r;

	dispatch_project_pipeline(render, src_samplers, src_image_views, src_rects, src_foveation, NULL, NULL,
	                          target_image, target_image_view, target_final_layout, views,
	                          r->compute.distortion.pipeline, false);
}

void
render_compute_projection_inset(struct render_compute *render,
                                VkSampler src_samplers[XRT_MAX_VIEWS],
                                VkImageView src_image_views[XRT_MAX_VIEWS],
                                const struct xrt_normalized_rect src_rects[XRT_MAX_VIEWS],
                                VkSampler inset_samplers[XRT_MAX_VIEWS],
                                VkImageView inset_image_views[XRT_MAX_VIEWS],
                                const struct xrt_normalized_rect inset_rects[XRT_MAX_VIEWS],
                                const struct xrt_pose src_poses[XRT_MAX_VIEWS],
                                const struct xrt_fov src_fovs[XRT_MAX_VIEWS],
                                const struct xrt_fov inset_fovs[XRT_MAX_VIEWS],
                                const struct xrt_pose new_poses_scanout_begin[XRT_MAX_VIEWS],
                                const struct xrt_pose new_poses_scanout_end[XRT_MAX_VIEWS],
                                bool do_timewarp,
                                VkImage target_image,
                                VkImageView target_image_view,
                                VkImageLayout target_final_layout,
                                const struct render_viewport_data views[XRT_MAX_VIEWS])
{
	assert(render->r != NULL);
	struct render_resources *r = render->r;

	struct render_compute_distortion_ubo_data *data =
	    (struct render_compute_distortion_ubo_data *)r->compute.distortion.ubo.mapped;

	for (uint32_t i = 0; i < r->view_count; ++i) {
		if (do_timewarp) {
			render_calc_time_warp_matrix(&src_poses[i], &src_fovs[i], &new_poses_scanout_begin[i],
			                             &data->transform_timewarp_scanout_begin[i]);
			render_calc_time_warp_matrix(&src_poses[i], &src_fovs[i], &new_poses_scanout_end[i],
			                             &data->transform_timewarp_scanout_end[i]);
			data->pre_transforms[i] = r->distortion.uv_to_tanangle[i];
		}
		data->has_depth[i].value = 0;

		render_calc_inset_from_context_uv(&src_fovs[i], &inset_fovs[i], &data->inset_from_context[i]);
		data->inset_post_transforms[i] = inset_rects[i];
	}

	dispatch_project_pipeline(
	    render, src_samplers, src_image_views, src_rects, NULL, inset_samplers, inset_image_views, target_image,
	    target_image_view, target_final_layout, views,
	    do_timewarp ? r->compute.distortion.timewarp_pipeline : r->compute.distortion.pipeline, true);
}

void
render_compute_clear(struct render_compute *render,
                     VkImage target_image,
                     VkImageView target_image_view,
                     VkImageLayout target_final_layout,
                     const struct render_viewport_data views[XRT_MAX_VIEWS])
{
	assert(render->r != NULL);

	struct vk_bundle *vk = vk_from_render(render);
	struct render_resources *r = render->r;


	/*
	 * UBO
	 */

	// Calculate transforms.
	struct xrt_matrix_4x4 transforms[XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < render->r->view_count; i++) {
		math_matrix_4x4_identity(&transforms[i]);
	}

	struct render_compute_distortion_ubo_data *data =
	    (struct render_compute_distortion_ubo_data *)r->compute.clear.ubo.mapped;
	for (uint32_t i = 0; i < render->r->view_count; ++i) {
		data->views[i] = views[i];
	}

	/*
	 * Source, target and distortion images.
	 */

	VkImageSubresourceRange subresource_range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .baseMipLevel = 0,
	    .levelCount = VK_REMAINING_MIP_LEVELS,
	    .baseArrayLayer = 0,
	    .layerCount = VK_REMAINING_ARRAY_LAYERS,
	};

	vk_cmd_image_barrier_gpu_locked( //
	    vk,                          //
	    r->cmd,                      //
	    target_image,                //
	    0,                           //
	    VK_ACCESS_SHADER_WRITE_BIT,  //
	    VK_IMAGE_LAYOUT_UNDEFINED,   //
	    VK_IMAGE_LAYOUT_GENERAL,     //
	    subresource_range);          //

	VkSampler sampler = r->samplers.mock;
	VkSampler src_samplers[2 * XRT_MAX_VIEWS];
	VkImageView src_image_views[2 * XRT_MAX_VIEWS];
	VkSampler distortion_samplers[3 * XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < render->r->view_count; ++i) {
		src_samplers[i] = sampler;
		src_image_views[i] = r->mock.color.image_view;
		// The shared layout always includes a depth descriptor for each view.
		// Clear does not sample depth, so keep those descriptors valid by
		// binding the same mock color image used by the color slots.
		src_samplers[XRT_MAX_VIEWS + i] = sampler;
		src_image_views[XRT_MAX_VIEWS + i] = r->mock.color.image_view;
		distortion_samplers[3 * i + 0] = sampler;
		distortion_samplers[3 * i + 1] = sampler;
		distortion_samplers[3 * i + 2] = sampler;
	}

	update_compute_shared_descriptor_set( //
	    vk,                               //
	    r->compute.src_binding,           //
	    src_samplers,                     //
	    src_image_views,                  //
	    r->compute.distortion_binding,    //
	    distortion_samplers,              //
	    r->distortion.image_views,        //
	    r->compute.target_binding,        //
	    target_image_view,                //
	    r->compute.ubo_binding,           //
	    r->compute.clear.ubo.buffer,      //
	    VK_WHOLE_SIZE,                    // ubo_size
	    render->shared_descriptor_set,    // descriptor_set
	    render->r->view_count);           //

	vk->vkCmdBindPipeline(              //
	    r->cmd,                         //
	    VK_PIPELINE_BIND_POINT_COMPUTE, // pipelineBindPoint
	    r->compute.clear.pipeline);     // pipeline

	vk->vkCmdBindDescriptorSets(               //
	    r->cmd,                                //
	    VK_PIPELINE_BIND_POINT_COMPUTE,        // pipelineBindPoint
	    r->compute.distortion.pipeline_layout, // layout
	    0,                                     // firstSet
	    1,                                     // descriptorSetCount
	    &render->shared_descriptor_set,        // pDescriptorSets
	    0,                                     // dynamicOffsetCount
	    NULL);                                 // pDynamicOffsets


	uint32_t w = 0, h = 0;
	calc_dispatch_dims_views(views, render->r->view_count, &w, &h);
	assert(w != 0 && h != 0);

	vk->vkCmdDispatch(  //
	    r->cmd,         //
	    w,              // groupCountX
	    h,              // groupCountY
	    r->view_count); // groupCountZ

	VkImageMemoryBarrier memoryBarrier = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
	    .newLayout = target_final_layout,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = target_image,
	    .subresourceRange = subresource_range,
	};

	vk->vkCmdPipelineBarrier(                 //
	    r->cmd,                               //
	    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, //
	    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,    //
	    0,                                    //
	    0,                                    //
	    NULL,                                 //
	    0,                                    //
	    NULL,                                 //
	    1,                                    //
	    &memoryBarrier);                      //
}
