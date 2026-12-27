// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Opt-in torn adaptive depth-mesh reprojection with stencil opposite-eye recovery.
 * @ingroup aux_render
 */

#include "render/render_depth_mesh.h"
#include "render/render_interface.h"

#include "math/m_api.h"
#include "os/os_time.h"
#include "util/u_debug.h"
#include "util/u_logging.h"
#include "util/u_misc.h"
#include "vk/vk_mini_helpers.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DEPTH_MESH_MERGE_LEVELS 5
#define DEPTH_MESH_FILL_LEVELS 6
#define DEPTH_MESH_MOTION_LEVELS 4
#define DEPTH_MESH_CAMERA_BYTES (8 * sizeof(float))
// Stop predicting object motion during stalls, while retaining ordinary head reprojection.
#define ASW_HISTORY_LIMIT_NS 100000000

DEBUG_GET_ONCE_BOOL_OPTION(depth_mesh, "XRT_COMPOSITOR_DEPTH_MESH", false)
DEBUG_GET_ONCE_NUM_OPTION(depth_mesh_decimation, "XRT_COMPOSITOR_DEPTH_MESH_DECIMATION", 2)
DEBUG_GET_ONCE_FLOAT_OPTION(depth_mesh_min_translation_mm, "XRT_COMPOSITOR_DEPTH_MESH_MIN_TRANSLATION_MM", 2.0f)
DEBUG_GET_ONCE_BOOL_OPTION(depth_mesh_opposite_eye, "XRT_COMPOSITOR_DEPTH_MESH_OPPOSITE_EYE", true)

struct dm_image
{
	VkImage image;
	VkDeviceMemory memory;
	VkImageView view;
	VkExtent2D extent;
};

struct dm_ingest_key
{
	bool valid;
	VkImageView depth_view;
	struct xrt_normalized_rect depth_norm_rect;
	float min_depth;
	float max_depth;
	float near_z;
	float far_z;
	struct xrt_pose src_pose;
	uint32_t mesh_w;
	uint32_t mesh_h;
	uint32_t decimation;
};

struct dm_eye_mesh
{
	struct dm_image inv_depth;
	struct dm_image corners;
	struct dm_image sides;
	struct dm_image merged[DEPTH_MESH_MERGE_LEVELS];
	struct dm_image records[DEPTH_MESH_MERGE_LEVELS];
	struct render_buffer draw_args;
	struct render_buffer draw_list;

	VkDescriptorSet ingest_set;
	VkDescriptorSet merge_sets[DEPTH_MESH_MERGE_LEVELS];
	VkDescriptorSet emit_set;

	// ASW residual optical-flow resources (per eye).
	struct dm_image motion_field; // mesh_w x mesh_h RGBA16F: (uv_vx, uv_vy, conf, dynMask)
	struct dm_image prev_luma;
	struct dm_image curr_luma[DEPTH_MESH_MOTION_LEVELS];
	struct dm_image prev_valid[DEPTH_MESH_MOTION_LEVELS];
	uint32_t motion_levels;
	struct dm_image flow_lvl[2]; // Finest and coarsest search levels.
	struct dm_image prev_z;
	VkFramebuffer prev_reproj_fb;
	VkDescriptorSet motion_reproj_set;
	VkDescriptorSet motion_pyr_sets[DEPTH_MESH_MOTION_LEVELS];
	VkDescriptorSet motion_flow_sets[2];
	VkDescriptorSet motion_filt_set;
	VkDescriptorSet asw_color_reproj_set;
	VkDescriptorSet asw_color_final_set;
	bool has_prev_luma;
	bool has_motion;
	bool inv_depth_cleared;
	struct xrt_pose prev_pose;
	struct xrt_fov prev_fov;
	int64_t curr_submit_ns;
	int64_t app_dt_ns;

	struct dm_ingest_key cached_key;
	uint32_t mesh_w;
	uint32_t mesh_h;
};

struct render_depth_mesh
{
	bool failed;
	bool logged_init;

	VkFormat color_format;
	VkFormat depth_stencil_format;

	PFN_vkCmdUpdateBuffer cmd_update_buffer;
	PFN_vkCmdDrawIndirect cmd_draw_indirect;

	VkDescriptorPool pool;

	VkDescriptorSetLayout ingest_dsl;
	VkPipelineLayout ingest_pl;
	VkPipeline ingest_pipe;

	VkDescriptorSetLayout merge_dsl;
	VkPipelineLayout merge_pl;
	VkPipeline merge_pipe;

	VkDescriptorSetLayout emit_dsl;
	VkPipelineLayout emit_pl;
	VkPipeline emit_pipe;

	VkDescriptorSetLayout warp_dsl;
	VkPipelineLayout warp_pl;
	VkRenderPass render_pass;
	VkPipeline primary_pipe;
	VkPipeline opposite_pipe;

	VkDescriptorSetLayout fill_down_dsl;
	VkPipelineLayout fill_down_pl;
	VkPipeline fill_down_pipe;

	VkDescriptorSetLayout fill_up_dsl;
	VkPipelineLayout fill_up_pl;
	VkRenderPass fill_render_pass;
	VkPipeline fill_up_pipe;

	// ASW residual optical-flow pipelines.
	VkRenderPass motion_reproj_pass;
	VkPipeline motion_reproj_pipe;
	VkDescriptorSetLayout motion_pyr_dsl;
	VkPipelineLayout motion_pyr_pl;
	VkPipeline motion_pyr_pipe;
	VkDescriptorSetLayout motion_camera_dsl;
	VkPipelineLayout motion_camera_pl;
	VkPipeline motion_camera_pipe;
	VkDescriptorSet motion_camera_set;
	struct render_buffer motion_camera[2]; // Movement of the whole view, as seen from each eye.
	bool motion_camera_valid;              // Whether those hold an estimate since the last reset.
	VkDescriptorSetLayout motion_flow_dsl;
	VkPipelineLayout motion_flow_pl;
	VkPipeline motion_flow_pipe;
	VkDescriptorSetLayout motion_filt_dsl;
	VkPipelineLayout motion_filt_pl;
	VkPipeline motion_filt_pipe;

	// Color-only ASW 1.0 pipelines (fallback when app submits no depth layer).
	VkDescriptorSetLayout asw_color_dsl;
	VkPipelineLayout asw_color_pl;
	VkPipeline asw_color_reproj_pipe;
	VkPipeline asw_color_final_pipe;

	VkSampler nearest_sampler;
	VkSampler linear_sampler;

	VkExtent2D target_extent;
	struct dm_image out_color[2];
	struct dm_image depth_stencil;
	VkImageView depth_only_view;
	struct dm_image fill_pyr[DEPTH_MESH_FILL_LEVELS];
	VkFramebuffer framebuffers[2];
	VkFramebuffer fill_framebuffers[2];
	VkDescriptorSet warp_sets[2][2]; // [target_eye][0=primary, 1=opposite]
	VkDescriptorSet fill_down_l0_sets[2];
	VkDescriptorSet fill_down_next_sets[DEPTH_MESH_FILL_LEVELS - 1];
	VkDescriptorSet fill_up_set;

	struct dm_eye_mesh eyes[2];

	// Tracks the last seen submission to detect frame reuse even when depth mesh was skipped.
	bool has_last_seen;
	VkImageView last_color_views[2];
	VkImageView last_depth_views[2];
	struct xrt_pose last_src_poses[2];
	uint32_t asw_active_frames;
	int64_t last_source_ns;
	bool last_has_depth;
};

struct dm_ingest_push
{
	float depth_rect[4];
	float depth_range[4];
	float thresholds[4];
	int32_t dims[4];
};

struct dm_merge_push
{
	int32_t out_size[2];
	int32_t level;
	float rel_tol;
	int32_t check_motion;
};

struct dm_emit_push
{
	int32_t size[2];
	int32_t levels;
	int32_t pad;
};

struct dm_warp_push
{
	float source_to_target[16];
	float source_fov[4];
	float target_fov[4];
	float color_rect[4];
	float grid[4];
};

struct dm_fill_down_push
{
	int32_t src_size[2];
	int32_t dst_size[2];
	int32_t level;
};

struct dm_motion_pyr_push
{
	float color_rect[4];
	int32_t dst_size[2];
	int32_t src_size[2];
	int32_t mode;
	int32_t pad;
};

struct dm_motion_flow_push
{
	int32_t size[2];
	int32_t coarse_size[2];
	int32_t search_radius;
	int32_t has_coarse;
	int32_t is_final;
	float zero_margin;
	float fov[4];
	int32_t use_camera;
};

struct dm_motion_camera_push
{
	float fov[4];
	float eye_turn[4];
	float eye_shift[4];
};

struct dm_motion_filt_push
{
	int32_t size[2];
	float depth_rel_tol;
	float dyn_thresh_lo;
	float dyn_thresh_hi;
	int32_t use_camera;
};

static void
dm_image_fini(struct vk_bundle *vk, struct dm_image *img)
{
	D(ImageView, img->view);
	D(Image, img->image);
	DF(Memory, img->memory);
	img->extent.width = 0;
	img->extent.height = 0;
}

static VkResult
dm_image_init(struct vk_bundle *vk,
              struct dm_image *img,
              VkExtent2D extent,
              VkFormat format,
              VkImageUsageFlags usage,
              VkImageAspectFlags aspect)
{
	VkResult ret = vk_create_image_simple(vk, extent, format, usage, &img->memory, &img->image);
	VK_CHK_AND_RET(ret, "vk_create_image_simple");

	VkImageSubresourceRange range = {
	    .aspectMask = aspect,
	    .baseMipLevel = 0,
	    .levelCount = 1,
	    .baseArrayLayer = 0,
	    .layerCount = 1,
	};
	ret = vk_create_view(vk, img->image, VK_IMAGE_VIEW_TYPE_2D, format, range, &img->view);
	if (ret != VK_SUCCESS) {
		dm_image_fini(vk, img);
		return ret;
	}
	img->extent = extent;
	return VK_SUCCESS;
}

static void
dm_eye_mesh_fini(struct vk_bundle *vk, struct dm_eye_mesh *em)
{
	D(Framebuffer, em->prev_reproj_fb);
	dm_image_fini(vk, &em->motion_field);
	dm_image_fini(vk, &em->prev_luma);
	for (uint32_t l = 0; l < DEPTH_MESH_MOTION_LEVELS; ++l) {
		dm_image_fini(vk, &em->curr_luma[l]);
		dm_image_fini(vk, &em->prev_valid[l]);
	}
	for (uint32_t l = 0; l < 2; ++l) {
		dm_image_fini(vk, &em->flow_lvl[l]);
	}
	dm_image_fini(vk, &em->prev_z);
	em->has_prev_luma = false;
	em->has_motion = false;
	em->inv_depth_cleared = false;
	em->curr_submit_ns = 0;
	em->app_dt_ns = 0;

	dm_image_fini(vk, &em->inv_depth);
	dm_image_fini(vk, &em->corners);
	dm_image_fini(vk, &em->sides);
	for (uint32_t l = 0; l < DEPTH_MESH_MERGE_LEVELS; ++l) {
		dm_image_fini(vk, &em->merged[l]);
		dm_image_fini(vk, &em->records[l]);
	}
	render_buffer_fini(vk, &em->draw_args);
	render_buffer_fini(vk, &em->draw_list);
	em->mesh_w = 0;
	em->mesh_h = 0;
	em->cached_key.valid = false;
}

static void
dm_targets_fini(struct vk_bundle *vk, struct render_depth_mesh *dm)
{
	for (uint32_t i = 0; i < 2; ++i) {
		D(Framebuffer, dm->framebuffers[i]);
		D(Framebuffer, dm->fill_framebuffers[i]);
		dm_image_fini(vk, &dm->out_color[i]);
	}
	for (uint32_t l = 0; l < DEPTH_MESH_FILL_LEVELS; ++l) {
		dm_image_fini(vk, &dm->fill_pyr[l]);
	}
	D(ImageView, dm->depth_only_view);
	dm_image_fini(vk, &dm->depth_stencil);
	dm->target_extent.width = 0;
	dm->target_extent.height = 0;
}

static void
dm_destroy(struct vk_bundle *vk, struct render_depth_mesh *dm)
{
	if (dm == NULL) {
		return;
	}
	for (uint32_t i = 0; i < 2; ++i) {
		dm_eye_mesh_fini(vk, &dm->eyes[i]);
	}
	dm_targets_fini(vk, dm);

	D(Pipeline, dm->ingest_pipe);
	D(PipelineLayout, dm->ingest_pl);
	D(DescriptorSetLayout, dm->ingest_dsl);

	D(Pipeline, dm->merge_pipe);
	D(PipelineLayout, dm->merge_pl);
	D(DescriptorSetLayout, dm->merge_dsl);

	D(Pipeline, dm->emit_pipe);
	D(PipelineLayout, dm->emit_pl);
	D(DescriptorSetLayout, dm->emit_dsl);

	D(Pipeline, dm->primary_pipe);
	D(Pipeline, dm->opposite_pipe);
	D(RenderPass, dm->render_pass);
	D(PipelineLayout, dm->warp_pl);
	D(DescriptorSetLayout, dm->warp_dsl);

	D(Pipeline, dm->fill_down_pipe);
	D(PipelineLayout, dm->fill_down_pl);
	D(DescriptorSetLayout, dm->fill_down_dsl);

	D(Pipeline, dm->fill_up_pipe);
	D(RenderPass, dm->fill_render_pass);
	D(PipelineLayout, dm->fill_up_pl);
	D(DescriptorSetLayout, dm->fill_up_dsl);

	D(Pipeline, dm->motion_reproj_pipe);
	D(RenderPass, dm->motion_reproj_pass);
	D(Pipeline, dm->motion_pyr_pipe);
	D(PipelineLayout, dm->motion_pyr_pl);
	D(DescriptorSetLayout, dm->motion_pyr_dsl);
	D(Pipeline, dm->motion_camera_pipe);
	D(PipelineLayout, dm->motion_camera_pl);
	D(DescriptorSetLayout, dm->motion_camera_dsl);
	render_buffer_fini(vk, &dm->motion_camera[0]);
	render_buffer_fini(vk, &dm->motion_camera[1]);
	D(Pipeline, dm->motion_flow_pipe);
	D(PipelineLayout, dm->motion_flow_pl);
	D(DescriptorSetLayout, dm->motion_flow_dsl);
	D(Pipeline, dm->motion_filt_pipe);
	D(PipelineLayout, dm->motion_filt_pl);
	D(DescriptorSetLayout, dm->motion_filt_dsl);

	D(Pipeline, dm->asw_color_reproj_pipe);
	D(Pipeline, dm->asw_color_final_pipe);
	D(PipelineLayout, dm->asw_color_pl);
	D(DescriptorSetLayout, dm->asw_color_dsl);

	D(Sampler, dm->nearest_sampler);
	D(Sampler, dm->linear_sampler);
	D(DescriptorPool, dm->pool);
	free(dm);
}

static VkFormat
choose_color_format(struct vk_bundle *vk)
{
	const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
	                                  VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
	                                  VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
	VkFormatProperties props;
	vk->vkGetPhysicalDeviceFormatProperties(vk->physical_device, VK_FORMAT_A2B10G10R10_UNORM_PACK32, &props);
	if ((props.optimalTilingFeatures & need) == need) {
		return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
	}
	return VK_FORMAT_R16G16B16A16_SFLOAT;
}

static VkFormat
choose_depth_stencil_format(struct vk_bundle *vk)
{
	VkFormatProperties props;
	vk->vkGetPhysicalDeviceFormatProperties(vk->physical_device, VK_FORMAT_D32_SFLOAT_S8_UINT, &props);
	if ((props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0) {
		return VK_FORMAT_D32_SFLOAT_S8_UINT;
	}
	return VK_FORMAT_D24_UNORM_S8_UINT;
}

static VkResult
create_compute_pipeline(struct vk_bundle *vk,
                        VkPipelineCache cache,
                        VkShaderModule module,
                        VkPipelineLayout layout,
                        VkPipeline *out_pipe)
{
	VkComputePipelineCreateInfo info = {
	    .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
	    .stage =
	        {
	            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
	            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
	            .module = module,
	            .pName = "main",
	        },
	    .layout = layout,
	};
	return vk->vkCreateComputePipelines(vk->device, cache, 1, &info, NULL, out_pipe);
}

enum dm_stencil_mode
{
	DM_STENCIL_PRIMARY = 0,
	DM_STENCIL_OPPOSITE = 1,
	DM_STENCIL_ROTATION = 2,
	DM_STENCIL_NONE = 3,
	DM_STENCIL_FULLSCREEN_NONE = 4,
};

static VkResult
create_warp_pipeline(struct vk_bundle *vk,
                     VkPipelineCache cache,
                     VkRenderPass rp,
                     VkPipelineLayout layout,
                     VkShaderModule vert,
                     VkShaderModule frag,
                     enum dm_stencil_mode mode,
                     VkPipeline *out_pipe)
{
	bool is_mesh = (mode != DM_STENCIL_ROTATION && mode != DM_STENCIL_FULLSCREEN_NONE);
	VkPipelineShaderStageCreateInfo stages[2] = {
	    {
	        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
	        .stage = VK_SHADER_STAGE_VERTEX_BIT,
	        .module = vert,
	        .pName = "main",
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
	        .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
	        .module = frag,
	        .pName = "main",
	    },
	};
	VkPipelineVertexInputStateCreateInfo vi = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
	};
	VkPipelineInputAssemblyStateCreateInfo ia = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
	    .topology = is_mesh ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
	};
	VkPipelineViewportStateCreateInfo vp = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
	    .viewportCount = 1,
	    .scissorCount = 1,
	};
	VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dyn = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
	    .dynamicStateCount = 2,
	    .pDynamicStates = dyn_states,
	};
	VkPipelineRasterizationStateCreateInfo rs = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
	    .polygonMode = VK_POLYGON_MODE_FILL,
	    .cullMode = VK_CULL_MODE_NONE,
	    .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
	    .lineWidth = 1.0f,
	};
	VkPipelineMultisampleStateCreateInfo ms = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
	    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
	};

	VkStencilOpState st = {
	    .failOp = VK_STENCIL_OP_KEEP,
	    .depthFailOp = VK_STENCIL_OP_KEEP,
	};
	if (mode == DM_STENCIL_PRIMARY) {
		st.compareOp = VK_COMPARE_OP_ALWAYS;
		st.passOp = VK_STENCIL_OP_REPLACE;
		st.compareMask = 0xFF;
		st.writeMask = 0x01;
		st.reference = 0x01;
	} else if (mode == DM_STENCIL_OPPOSITE) {
		st.compareOp = VK_COMPARE_OP_EQUAL;
		st.passOp = VK_STENCIL_OP_REPLACE;
		st.compareMask = 0x01;
		st.writeMask = 0x02;
		st.reference = 0x02;
	} else {
		st.compareOp = VK_COMPARE_OP_EQUAL;
		st.passOp = VK_STENCIL_OP_KEEP;
		st.compareMask = 0x03;
		st.writeMask = 0x00;
		st.reference = 0x00;
	}

	VkPipelineDepthStencilStateCreateInfo ds = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
	    .depthTestEnable = is_mesh ? VK_TRUE : VK_FALSE,
	    .depthWriteEnable = is_mesh ? VK_TRUE : VK_FALSE,
	    .depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL,
	    .stencilTestEnable = (mode != DM_STENCIL_NONE && mode != DM_STENCIL_FULLSCREEN_NONE) ? VK_TRUE : VK_FALSE,
	    .front = st,
	    .back = st,
	};
	VkPipelineColorBlendAttachmentState cba = {
	    .colorWriteMask =
	        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
	};
	VkPipelineColorBlendStateCreateInfo cb = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
	    .attachmentCount = 1,
	    .pAttachments = &cba,
	};
	VkGraphicsPipelineCreateInfo gp = {
	    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
	    .stageCount = 2,
	    .pStages = stages,
	    .pVertexInputState = &vi,
	    .pInputAssemblyState = &ia,
	    .pViewportState = &vp,
	    .pRasterizationState = &rs,
	    .pMultisampleState = &ms,
	    .pDepthStencilState = &ds,
	    .pColorBlendState = &cb,
	    .pDynamicState = &dyn,
	    .layout = layout,
	    .renderPass = rp,
	    .subpass = 0,
	};
	return vk->vkCreateGraphicsPipelines(vk->device, cache, 1, &gp, NULL, out_pipe);
}

static VkResult
dm_init_pipelines(struct render_resources *r, struct render_depth_mesh *dm)
{
	struct vk_bundle *vk = r->vk;
	VkResult ret;

	dm->color_format = choose_color_format(vk);
	dm->depth_stencil_format = choose_depth_stencil_format(vk);
	dm->cmd_update_buffer = (PFN_vkCmdUpdateBuffer)vk->vkGetDeviceProcAddr(vk->device, "vkCmdUpdateBuffer");
	dm->cmd_draw_indirect = (PFN_vkCmdDrawIndirect)vk->vkGetDeviceProcAddr(vk->device, "vkCmdDrawIndirect");
	if (dm->cmd_update_buffer == NULL || dm->cmd_draw_indirect == NULL) {
		return VK_ERROR_FEATURE_NOT_PRESENT;
	}

	// Descriptor pool: base 26 sets + 15 motion sets = 41 sets.
	VkDescriptorPoolSize pool_sizes[3] = {
	    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 128},
	    {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 224},
	    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32},
	};
	VkDescriptorPoolCreateInfo pool_ci = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
	    .maxSets = 64,
	    .poolSizeCount = 3,
	    .pPoolSizes = pool_sizes,
	};
	ret = vk->vkCreateDescriptorPool(vk->device, &pool_ci, NULL, &dm->pool);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorPool");

	ret = vk_create_sampler_with_filter(vk, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_FILTER_NEAREST,
	                                    &dm->nearest_sampler);
	VK_CHK_AND_RET(ret, "vk_create_sampler_with_filter(depth_mesh)");
	ret = vk_create_sampler_with_filter(vk, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_FILTER_LINEAR,
	                                    &dm->linear_sampler);
	VK_CHK_AND_RET(ret, "vk_create_sampler_with_filter(depth_mesh_linear)");

	// 1. Ingest pipeline
	VkDescriptorSetLayoutBinding ingest_b[4] = {
	    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	};
	VkDescriptorSetLayoutCreateInfo dsl_ci = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
	    .bindingCount = 4,
	    .pBindings = ingest_b,
	};
	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_ci, NULL, &dm->ingest_dsl);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout(ingest)");

	VkPushConstantRange pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(struct dm_ingest_push)};
	VkPipelineLayoutCreateInfo pl_ci = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
	    .setLayoutCount = 1,
	    .pSetLayouts = &dm->ingest_dsl,
	    .pushConstantRangeCount = 1,
	    .pPushConstantRanges = &pc,
	};
	ret = vk->vkCreatePipelineLayout(vk->device, &pl_ci, NULL, &dm->ingest_pl);
	VK_CHK_AND_RET(ret, "vkCreatePipelineLayout(ingest)");
	ret = create_compute_pipeline(vk, r->pipeline_cache, r->shaders->depth_mesh_ingest_comp, dm->ingest_pl,
	                              &dm->ingest_pipe);
	VK_CHK_AND_RET(ret, "create_compute_pipeline(ingest)");

	// 2. Merge pipeline
	VkDescriptorSetLayoutBinding merge_b[5] = {
	    {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	};
	dsl_ci.bindingCount = 5;
	dsl_ci.pBindings = merge_b;
	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_ci, NULL, &dm->merge_dsl);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout(merge)");

	pc.size = sizeof(struct dm_merge_push);
	pl_ci.pSetLayouts = &dm->merge_dsl;
	ret = vk->vkCreatePipelineLayout(vk->device, &pl_ci, NULL, &dm->merge_pl);
	VK_CHK_AND_RET(ret, "vkCreatePipelineLayout(merge)");
	ret = create_compute_pipeline(vk, r->pipeline_cache, r->shaders->depth_mesh_merge_comp, dm->merge_pl,
	                              &dm->merge_pipe);
	VK_CHK_AND_RET(ret, "create_compute_pipeline(merge)");

	// 3. Emit pipeline
	VkDescriptorSetLayoutBinding emit_b[8] = {
	    {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	};
	dsl_ci.bindingCount = 8;
	dsl_ci.pBindings = emit_b;
	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_ci, NULL, &dm->emit_dsl);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout(emit)");

	pc.size = sizeof(struct dm_emit_push);
	pl_ci.pSetLayouts = &dm->emit_dsl;
	ret = vk->vkCreatePipelineLayout(vk->device, &pl_ci, NULL, &dm->emit_pl);
	VK_CHK_AND_RET(ret, "vkCreatePipelineLayout(emit)");
	ret = create_compute_pipeline(vk, r->pipeline_cache, r->shaders->depth_mesh_emit_comp, dm->emit_pl,
	                              &dm->emit_pipe);
	VK_CHK_AND_RET(ret, "create_compute_pipeline(emit)");

	for (uint32_t i = 0; i < 2; ++i) {
		ret = render_buffer_init(vk, &dm->motion_camera[i], VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
		                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DEPTH_MESH_CAMERA_BYTES);
		VK_CHK_AND_RET(ret, "render_buffer_init(motion_camera)");
	}

	// 4. Warp render pass & pipelines
	VkDescriptorSetLayoutBinding warp_b[6] = {
	    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
	    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
	    {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
	    {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
	    {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
	    {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
	};
	dsl_ci.bindingCount = 6;
	dsl_ci.pBindings = warp_b;
	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_ci, NULL, &dm->warp_dsl);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout(warp)");

	VkPushConstantRange warp_pc = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
	                               sizeof(struct dm_warp_push)};
	pl_ci.pSetLayouts = &dm->warp_dsl;
	pl_ci.pPushConstantRanges = &warp_pc;
	ret = vk->vkCreatePipelineLayout(vk->device, &pl_ci, NULL, &dm->warp_pl);
	VK_CHK_AND_RET(ret, "vkCreatePipelineLayout(warp)");

	VkAttachmentDescription atts[2] = {
	    {
	        .format = dm->color_format,
	        .samples = VK_SAMPLE_COUNT_1_BIT,
	        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
	        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	        .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    },
	    {
	        .format = dm->depth_stencil_format,
	        .samples = VK_SAMPLE_COUNT_1_BIT,
	        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
	        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
	        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
	        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	        .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
	    },
	};
	VkAttachmentReference color_ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
	VkAttachmentReference ds_ref = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
	VkSubpassDescription subpass = {
	    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
	    .colorAttachmentCount = 1,
	    .pColorAttachments = &color_ref,
	    .pDepthStencilAttachment = &ds_ref,
	};
	VkSubpassDependency deps[2] = {
	    {
	        .srcSubpass = VK_SUBPASS_EXTERNAL,
	        .dstSubpass = 0,
	        .srcStageMask = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
	        .dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
	        .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
	        .dstAccessMask =
	            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
	        .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
	    },
	    {
	        .srcSubpass = 0,
	        .dstSubpass = VK_SUBPASS_EXTERNAL,
	        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
	        .dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
	        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
	        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    },
	};
	VkRenderPassCreateInfo rp_ci = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
	    .attachmentCount = 2,
	    .pAttachments = atts,
	    .subpassCount = 1,
	    .pSubpasses = &subpass,
	    .dependencyCount = 2,
	    .pDependencies = deps,
	};
	ret = vk->vkCreateRenderPass(vk->device, &rp_ci, NULL, &dm->render_pass);
	VK_CHK_AND_RET(ret, "vkCreateRenderPass(depth_mesh)");

	ret = create_warp_pipeline(vk, r->pipeline_cache, dm->render_pass, dm->warp_pl,
	                           r->shaders->depth_mesh_warp_vert, r->shaders->depth_mesh_warp_frag,
	                           DM_STENCIL_PRIMARY, &dm->primary_pipe);
	VK_CHK_AND_RET(ret, "create_warp_pipeline(primary)");
	ret = create_warp_pipeline(vk, r->pipeline_cache, dm->render_pass, dm->warp_pl,
	                           r->shaders->depth_mesh_warp_vert, r->shaders->depth_mesh_warp_frag,
	                           DM_STENCIL_OPPOSITE, &dm->opposite_pipe);
	VK_CHK_AND_RET(ret, "create_warp_pipeline(opposite)");

	// 5. Farthest-depth mip pyramid downsample pipeline (compute).
	VkDescriptorSetLayoutBinding fd_b[3] = {
	    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	};
	dsl_ci.bindingCount = 3;
	dsl_ci.pBindings = fd_b;
	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_ci, NULL, &dm->fill_down_dsl);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout(fill_down)");

	VkPushConstantRange fd_pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(struct dm_fill_down_push)};
	pl_ci.pSetLayouts = &dm->fill_down_dsl;
	pl_ci.pushConstantRangeCount = 1;
	pl_ci.pPushConstantRanges = &fd_pc;
	ret = vk->vkCreatePipelineLayout(vk->device, &pl_ci, NULL, &dm->fill_down_pl);
	VK_CHK_AND_RET(ret, "vkCreatePipelineLayout(fill_down)");
	ret = create_compute_pipeline(vk, r->pipeline_cache, r->shaders->depth_mesh_fill_down_comp, dm->fill_down_pl,
	                              &dm->fill_down_pipe);
	VK_CHK_AND_RET(ret, "create_compute_pipeline(fill_down)");

	// 6. Stencil-masked O(1) background fill-up render pass & pipeline.
	VkDescriptorSetLayoutBinding fu_b[DEPTH_MESH_FILL_LEVELS];
	for (uint32_t l = 0; l < DEPTH_MESH_FILL_LEVELS; ++l) {
		fu_b[l] = (VkDescriptorSetLayoutBinding){
		    l, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
	}
	dsl_ci.bindingCount = DEPTH_MESH_FILL_LEVELS;
	dsl_ci.pBindings = fu_b;
	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_ci, NULL, &dm->fill_up_dsl);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout(fill_up)");

	pl_ci.pSetLayouts = &dm->fill_up_dsl;
	pl_ci.pushConstantRangeCount = 0;
	pl_ci.pPushConstantRanges = NULL;
	ret = vk->vkCreatePipelineLayout(vk->device, &pl_ci, NULL, &dm->fill_up_pl);
	VK_CHK_AND_RET(ret, "vkCreatePipelineLayout(fill_up)");

	VkAttachmentDescription fill_atts[2] = {
	    {
	        .format = dm->color_format,
	        .samples = VK_SAMPLE_COUNT_1_BIT,
	        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
	        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	        .initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	        .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    },
	    {
	        .format = dm->depth_stencil_format,
	        .samples = VK_SAMPLE_COUNT_1_BIT,
	        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	        .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
	        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	        .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
	        .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
	    },
	};
	VkSubpassDependency fill_deps[2] = {
	    {
	        .srcSubpass = VK_SUBPASS_EXTERNAL,
	        .dstSubpass = 0,
	        .srcStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
	        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
	                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	        .srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
	        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
	                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
	    },
	    {
	        .srcSubpass = 0,
	        .dstSubpass = VK_SUBPASS_EXTERNAL,
	        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	        .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
	        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    },
	};
	VkRenderPassCreateInfo fill_rp_ci = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
	    .attachmentCount = 2,
	    .pAttachments = fill_atts,
	    .subpassCount = 1,
	    .pSubpasses = &subpass,
	    .dependencyCount = 2,
	    .pDependencies = fill_deps,
	};
	ret = vk->vkCreateRenderPass(vk->device, &fill_rp_ci, NULL, &dm->fill_render_pass);
	VK_CHK_AND_RET(ret, "vkCreateRenderPass(depth_mesh_fill)");

	ret = create_warp_pipeline(vk, r->pipeline_cache, dm->fill_render_pass, dm->fill_up_pl,
	                           r->shaders->fullscreen_vert, r->shaders->depth_mesh_fill_up_frag,
	                           DM_STENCIL_ROTATION, &dm->fill_up_pipe);
	VK_CHK_AND_RET(ret, "create_warp_pipeline(fill_up)");

	// 7. ASW residual optical-flow render pass & compute pipelines.
	VkAttachmentDescription mr_atts[2] = {
	    {
	        .format = VK_FORMAT_R16G16_SFLOAT,
	        .samples = VK_SAMPLE_COUNT_1_BIT,
	        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
	        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	        .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
	    },
	    {
	        .format = VK_FORMAT_D32_SFLOAT,
	        .samples = VK_SAMPLE_COUNT_1_BIT,
	        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
	        .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	        .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
	    },
	};
	VkRenderPassCreateInfo mr_rp_ci = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
	    .attachmentCount = 2,
	    .pAttachments = mr_atts,
	    .subpassCount = 1,
	    .pSubpasses = &subpass,
	};
	ret = vk->vkCreateRenderPass(vk->device, &mr_rp_ci, NULL, &dm->motion_reproj_pass);
	VK_CHK_AND_RET(ret, "vkCreateRenderPass(motion_reproj)");
	ret = create_warp_pipeline(vk, r->pipeline_cache, dm->motion_reproj_pass, dm->warp_pl,
	                           r->shaders->depth_mesh_warp_vert, r->shaders->depth_mesh_motion_luma_frag,
	                           DM_STENCIL_NONE, &dm->motion_reproj_pipe);
	VK_CHK_AND_RET(ret, "create_warp_pipeline(motion_reproj)");

	VkDescriptorSetLayoutBinding mpyr_b[4] = {
	    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	};
	dsl_ci.bindingCount = 4;
	dsl_ci.pBindings = mpyr_b;
	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_ci, NULL, &dm->motion_pyr_dsl);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout(motion_pyr)");
	VkPushConstantRange mpyr_pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(struct dm_motion_pyr_push)};
	pl_ci.pSetLayouts = &dm->motion_pyr_dsl;
	pl_ci.pushConstantRangeCount = 1;
	pl_ci.pPushConstantRanges = &mpyr_pc;
	ret = vk->vkCreatePipelineLayout(vk->device, &pl_ci, NULL, &dm->motion_pyr_pl);
	VK_CHK_AND_RET(ret, "vkCreatePipelineLayout(motion_pyr)");
	ret = create_compute_pipeline(vk, r->pipeline_cache, r->shaders->depth_mesh_motion_pyramid_comp,
	                              dm->motion_pyr_pl, &dm->motion_pyr_pipe);
	VK_CHK_AND_RET(ret, "create_compute_pipeline(motion_pyr)");

	VkDescriptorSetLayoutBinding mcam_b[7];
	for (uint32_t b = 0; b < 7; ++b) {
		mcam_b[b] = (VkDescriptorSetLayoutBinding){b,
		                                           b < 4    ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
		                                           : b == 4 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
		                                                    : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		                                           1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
	}
	dsl_ci.bindingCount = 7;
	dsl_ci.pBindings = mcam_b;
	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_ci, NULL, &dm->motion_camera_dsl);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout(motion_camera)");
	VkPushConstantRange mcam_pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(struct dm_motion_camera_push)};
	pl_ci.pSetLayouts = &dm->motion_camera_dsl;
	pl_ci.pPushConstantRanges = &mcam_pc;
	ret = vk->vkCreatePipelineLayout(vk->device, &pl_ci, NULL, &dm->motion_camera_pl);
	VK_CHK_AND_RET(ret, "vkCreatePipelineLayout(motion_camera)");
	ret = create_compute_pipeline(vk, r->pipeline_cache, r->shaders->depth_mesh_motion_camera_comp,
	                              dm->motion_camera_pl, &dm->motion_camera_pipe);
	VK_CHK_AND_RET(ret, "create_compute_pipeline(motion_camera)");

	VkDescriptorSetLayoutBinding mflow_b[6] = {
	    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	};
	dsl_ci.bindingCount = 6;
	dsl_ci.pBindings = mflow_b;
	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_ci, NULL, &dm->motion_flow_dsl);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout(motion_flow)");
	VkPushConstantRange mflow_pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(struct dm_motion_flow_push)};
	pl_ci.pSetLayouts = &dm->motion_flow_dsl;
	pl_ci.pPushConstantRanges = &mflow_pc;
	ret = vk->vkCreatePipelineLayout(vk->device, &pl_ci, NULL, &dm->motion_flow_pl);
	VK_CHK_AND_RET(ret, "vkCreatePipelineLayout(motion_flow)");
	ret = create_compute_pipeline(vk, r->pipeline_cache, r->shaders->depth_mesh_motion_flow_comp,
	                              dm->motion_flow_pl, &dm->motion_flow_pipe);
	VK_CHK_AND_RET(ret, "create_compute_pipeline(motion_flow)");

	VkDescriptorSetLayoutBinding mfilt_b[4] = {
	    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	    {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
	};
	dsl_ci.bindingCount = 4;
	dsl_ci.pBindings = mfilt_b;
	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_ci, NULL, &dm->motion_filt_dsl);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout(motion_filt)");
	VkPushConstantRange mfilt_pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(struct dm_motion_filt_push)};
	pl_ci.pSetLayouts = &dm->motion_filt_dsl;
	pl_ci.pPushConstantRanges = &mfilt_pc;
	ret = vk->vkCreatePipelineLayout(vk->device, &pl_ci, NULL, &dm->motion_filt_pl);
	VK_CHK_AND_RET(ret, "vkCreatePipelineLayout(motion_filt)");
	ret = create_compute_pipeline(vk, r->pipeline_cache, r->shaders->depth_mesh_motion_filter_comp,
	                              dm->motion_filt_pl, &dm->motion_filt_pipe);
	VK_CHK_AND_RET(ret, "create_compute_pipeline(motion_filt)");

	// 8. Color-only ASW 1.0 pipelines (fallback when app submits no depth layer).
	VkDescriptorSetLayoutBinding aswc_b[2] = {
	    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
	    {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
	};
	dsl_ci.bindingCount = 2;
	dsl_ci.pBindings = aswc_b;
	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_ci, NULL, &dm->asw_color_dsl);
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout(asw_color)");
	VkPushConstantRange aswc_pc = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(struct dm_warp_push)};
	pl_ci.pSetLayouts = &dm->asw_color_dsl;
	pl_ci.pushConstantRangeCount = 1;
	pl_ci.pPushConstantRanges = &aswc_pc;
	ret = vk->vkCreatePipelineLayout(vk->device, &pl_ci, NULL, &dm->asw_color_pl);
	VK_CHK_AND_RET(ret, "vkCreatePipelineLayout(asw_color)");
	ret = create_warp_pipeline(vk, r->pipeline_cache, dm->motion_reproj_pass, dm->asw_color_pl,
	                           r->shaders->fullscreen_vert, r->shaders->depth_mesh_asw_color_frag,
	                           DM_STENCIL_FULLSCREEN_NONE, &dm->asw_color_reproj_pipe);
	VK_CHK_AND_RET(ret, "create_warp_pipeline(asw_color_reproj)");
	ret = create_warp_pipeline(vk, r->pipeline_cache, dm->render_pass, dm->asw_color_pl,
	                           r->shaders->fullscreen_vert, r->shaders->depth_mesh_asw_color_frag,
	                           DM_STENCIL_FULLSCREEN_NONE, &dm->asw_color_final_pipe);
	VK_CHK_AND_RET(ret, "create_warp_pipeline(asw_color_final)");

	// Allocate all descriptor sets once.
	VkDescriptorSetAllocateInfo ai = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
	    .descriptorPool = dm->pool,
	    .descriptorSetCount = 1,
	};
	for (uint32_t eye = 0; eye < 2; ++eye) {
		ai.pSetLayouts = &dm->ingest_dsl;
		ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->eyes[eye].ingest_set);
		VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(ingest)");
		ai.pSetLayouts = &dm->merge_dsl;
		for (uint32_t l = 0; l < DEPTH_MESH_MERGE_LEVELS; ++l) {
			ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->eyes[eye].merge_sets[l]);
			VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(merge)");
		}
		ai.pSetLayouts = &dm->emit_dsl;
		ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->eyes[eye].emit_set);
		VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(emit)");
		ai.pSetLayouts = &dm->warp_dsl;
		for (uint32_t s = 0; s < 2; ++s) {
			ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->warp_sets[eye][s]);
			VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(warp)");
		}
		ai.pSetLayouts = &dm->fill_down_dsl;
		ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->fill_down_l0_sets[eye]);
		VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(fill_down_l0)");

		ai.pSetLayouts = &dm->warp_dsl;
		ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->eyes[eye].motion_reproj_set);
		VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(motion_reproj)");
		ai.pSetLayouts = &dm->motion_pyr_dsl;
		for (uint32_t l = 0; l < DEPTH_MESH_MOTION_LEVELS; ++l) {
			ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->eyes[eye].motion_pyr_sets[l]);
			VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(motion_pyr)");
		}
		ai.pSetLayouts = &dm->motion_flow_dsl;
		for (uint32_t l = 0; l < 2; ++l) {
			ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->eyes[eye].motion_flow_sets[l]);
			VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(motion_flow)");
		}
		ai.pSetLayouts = &dm->motion_filt_dsl;
		ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->eyes[eye].motion_filt_set);
		VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(motion_filt)");
		ai.pSetLayouts = &dm->asw_color_dsl;
		ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->eyes[eye].asw_color_reproj_set);
		VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(asw_color_reproj)");
		ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->eyes[eye].asw_color_final_set);
		VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(asw_color_final)");
	}
	ai.pSetLayouts = &dm->fill_down_dsl;
	for (uint32_t l = 0; l < DEPTH_MESH_FILL_LEVELS - 1; ++l) {
		ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->fill_down_next_sets[l]);
		VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(fill_down_next)");
	}
	ai.pSetLayouts = &dm->motion_camera_dsl;
	ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->motion_camera_set);
	VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(motion_camera)");
	ai.pSetLayouts = &dm->fill_up_dsl;
	ret = vk->vkAllocateDescriptorSets(vk->device, &ai, &dm->fill_up_set);
	VK_CHK_AND_RET(ret, "vkAllocateDescriptorSets(fill_up)");

	return VK_SUCCESS;
}

static void
cmd_transition_general(struct vk_bundle *vk, VkCommandBuffer cmd, VkImage image);

static VkResult
dm_ensure_targets(struct vk_bundle *vk, VkCommandBuffer cmd, struct render_depth_mesh *dm, VkExtent2D extent)
{
	if (dm->target_extent.width == extent.width && dm->target_extent.height == extent.height) {
		return VK_SUCCESS;
	}
	dm_targets_fini(vk, dm);

	VkResult ret = dm_image_init(vk, &dm->depth_stencil, extent, dm->depth_stencil_format,
	                             VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
	                             VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
	VK_CHK_AND_RET(ret, "dm_image_init(depth_stencil)");

	VkImageSubresourceRange depth_range = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
	ret = vk_create_view(vk, dm->depth_stencil.image, VK_IMAGE_VIEW_TYPE_2D, dm->depth_stencil_format, depth_range,
	                     &dm->depth_only_view);
	VK_CHK_AND_RET(ret, "vk_create_view(depth_only)");

	for (uint32_t l = 0; l < DEPTH_MESH_FILL_LEVELS; ++l) {
		uint32_t pw = extent.width >> (l + 1);
		uint32_t ph = extent.height >> (l + 1);
		VkExtent2D pext = {pw > 0 ? pw : 1, ph > 0 ? ph : 1};
		ret = dm_image_init(vk, &dm->fill_pyr[l], pext, VK_FORMAT_R16G16B16A16_SFLOAT,
		                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
		VK_CHK_AND_RET(ret, "dm_image_init(fill_pyr)");
		cmd_transition_general(vk, cmd, dm->fill_pyr[l].image);
	}

	for (uint32_t i = 0; i < 2; ++i) {
		ret = dm_image_init(vk, &dm->out_color[i], extent, dm->color_format,
		                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
		                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
		                    VK_IMAGE_ASPECT_COLOR_BIT);
		VK_CHK_AND_RET(ret, "dm_image_init(out_color)");

		VkImageView atts[2] = {dm->out_color[i].view, dm->depth_stencil.view};
		VkFramebufferCreateInfo fb_ci = {
		    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		    .renderPass = dm->render_pass,
		    .attachmentCount = 2,
		    .pAttachments = atts,
		    .width = extent.width,
		    .height = extent.height,
		    .layers = 1,
		};
		ret = vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, &dm->framebuffers[i]);
		VK_CHK_AND_RET(ret, "vkCreateFramebuffer(depth_mesh)");

		fb_ci.renderPass = dm->fill_render_pass;
		ret = vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, &dm->fill_framebuffers[i]);
		VK_CHK_AND_RET(ret, "vkCreateFramebuffer(depth_mesh_fill)");

		// Bind level-0 fill downsample set for eye i: (out_color[i], depth_only_view) -> fill_pyr[0].
		VkDescriptorImageInfo c_info = {dm->nearest_sampler, dm->out_color[i].view,
		                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
		VkDescriptorImageInfo d_info = {dm->nearest_sampler, dm->depth_only_view,
		                                VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
		VkDescriptorImageInfo p0_info = {VK_NULL_HANDLE, dm->fill_pyr[0].view, VK_IMAGE_LAYOUT_GENERAL};
		VkWriteDescriptorSet fw[3] = {
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, dm->fill_down_l0_sets[i], 0, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &c_info, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, dm->fill_down_l0_sets[i], 1, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &d_info, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, dm->fill_down_l0_sets[i], 2, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &p0_info, NULL, NULL},
		};
		vk->vkUpdateDescriptorSets(vk->device, 3, fw, 0, NULL);
	}

	// Bind levels 1..5 fill downsample sets.
	VkDescriptorImageInfo d_info = {dm->nearest_sampler, dm->depth_only_view,
	                                VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
	for (uint32_t l = 1; l < DEPTH_MESH_FILL_LEVELS; ++l) {
		VkDescriptorImageInfo src_info = {dm->nearest_sampler, dm->fill_pyr[l - 1].view,
		                                  VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo dst_info = {VK_NULL_HANDLE, dm->fill_pyr[l].view, VK_IMAGE_LAYOUT_GENERAL};
		VkWriteDescriptorSet fw[3] = {
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, dm->fill_down_next_sets[l - 1], 0, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &src_info, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, dm->fill_down_next_sets[l - 1], 1, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &d_info, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, dm->fill_down_next_sets[l - 1], 2, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dst_info, NULL, NULL},
		};
		vk->vkUpdateDescriptorSets(vk->device, 3, fw, 0, NULL);
	}

	// Bind fill-up set (all 6 pyramid levels).
	VkDescriptorImageInfo pyr_infos[DEPTH_MESH_FILL_LEVELS];
	VkWriteDescriptorSet uw[DEPTH_MESH_FILL_LEVELS];
	for (uint32_t l = 0; l < DEPTH_MESH_FILL_LEVELS; ++l) {
		pyr_infos[l] = (VkDescriptorImageInfo){dm->nearest_sampler, dm->fill_pyr[l].view,
		                                       VK_IMAGE_LAYOUT_GENERAL};
		uw[l] = (VkWriteDescriptorSet){
		    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
		    .dstSet = dm->fill_up_set,
		    .dstBinding = l,
		    .descriptorCount = 1,
		    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		    .pImageInfo = &pyr_infos[l],
		};
	}
	vk->vkUpdateDescriptorSets(vk->device, DEPTH_MESH_FILL_LEVELS, uw, 0, NULL);

	dm->target_extent = extent;
	return VK_SUCCESS;
}

static void
cmd_transition_general(struct vk_bundle *vk, VkCommandBuffer cmd, VkImage image)
{
	VkImageMemoryBarrier b = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
	                         NULL, 0, NULL, 1, &b);
}

static VkResult
dm_ensure_eye_mesh(struct vk_bundle *vk,
                   VkCommandBuffer cmd,
                   struct render_depth_mesh *dm,
                   uint32_t eye,
                   uint32_t w,
                   uint32_t h)
{
	struct dm_eye_mesh *em = &dm->eyes[eye];
	if (em->mesh_w == w && em->mesh_h == h) {
		return VK_SUCCESS;
	}
	dm_eye_mesh_fini(vk, em);

	VkExtent2D ext = {w, h};
	const VkImageUsageFlags storage = VK_IMAGE_USAGE_STORAGE_BIT;
	VkResult ret;
	ret = dm_image_init(vk, &em->inv_depth, ext, VK_FORMAT_R32_SFLOAT, storage | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
	                    VK_IMAGE_ASPECT_COLOR_BIT);
	VK_CHK_AND_RET(ret, "dm_image_init(inv_depth)");
	ret = dm_image_init(vk, &em->corners, ext, VK_FORMAT_R32G32B32A32_SFLOAT, storage, VK_IMAGE_ASPECT_COLOR_BIT);
	VK_CHK_AND_RET(ret, "dm_image_init(corners)");
	ret = dm_image_init(vk, &em->sides, ext, VK_FORMAT_R8_UINT, storage, VK_IMAGE_ASPECT_COLOR_BIT);
	VK_CHK_AND_RET(ret, "dm_image_init(sides)");

	cmd_transition_general(vk, cmd, em->inv_depth.image);
	cmd_transition_general(vk, cmd, em->corners.image);
	cmd_transition_general(vk, cmd, em->sides.image);

	for (uint32_t l = 0; l < DEPTH_MESH_MERGE_LEVELS; ++l) {
		uint32_t bw = w >> (l + 1);
		uint32_t bh = h >> (l + 1);
		VkExtent2D bext = {bw > 0 ? bw : 1, bh > 0 ? bh : 1};
		ret = dm_image_init(vk, &em->merged[l], bext, VK_FORMAT_R8_UINT, storage, VK_IMAGE_ASPECT_COLOR_BIT);
		VK_CHK_AND_RET(ret, "dm_image_init(merged)");
		ret = dm_image_init(vk, &em->records[l], bext, VK_FORMAT_R32G32B32A32_SFLOAT, storage,
		                    VK_IMAGE_ASPECT_COLOR_BIT);
		VK_CHK_AND_RET(ret, "dm_image_init(records)");
		cmd_transition_general(vk, cmd, em->merged[l].image);
		cmd_transition_general(vk, cmd, em->records[l].image);
	}

	ret = render_buffer_init(vk, &em->draw_args,
	                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
	                             VK_BUFFER_USAGE_TRANSFER_DST_BIT,
	                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, sizeof(VkDrawIndirectCommand));
	VK_CHK_AND_RET(ret, "render_buffer_init(draw_args)");

	VkDeviceSize list_bytes = (VkDeviceSize)w * (VkDeviceSize)h * sizeof(uint32_t);
	ret = render_buffer_init(vk, &em->draw_list, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
	                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, list_bytes);
	VK_CHK_AND_RET(ret, "render_buffer_init(draw_list)");

	// Bind static internal storage images & buffers for ingest, merge, emit, and warp.
	VkDescriptorImageInfo inv_info = {VK_NULL_HANDLE, em->inv_depth.view, VK_IMAGE_LAYOUT_GENERAL};
	VkDescriptorImageInfo cor_info = {VK_NULL_HANDLE, em->corners.view, VK_IMAGE_LAYOUT_GENERAL};
	VkDescriptorImageInfo sid_info = {VK_NULL_HANDLE, em->sides.view, VK_IMAGE_LAYOUT_GENERAL};

	VkWriteDescriptorSet iw[3] = {
	    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->ingest_set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
	     &inv_info, NULL, NULL},
	    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->ingest_set, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
	     &cor_info, NULL, NULL},
	    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->ingest_set, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
	     &sid_info, NULL, NULL},
	};
	vk->vkUpdateDescriptorSets(vk->device, 3, iw, 0, NULL);

	VkDescriptorImageInfo em_imgs[6] = {
	    inv_info,
	    {VK_NULL_HANDLE, em->merged[0].view, VK_IMAGE_LAYOUT_GENERAL},
	    {VK_NULL_HANDLE, em->merged[1].view, VK_IMAGE_LAYOUT_GENERAL},
	    {VK_NULL_HANDLE, em->merged[2].view, VK_IMAGE_LAYOUT_GENERAL},
	    {VK_NULL_HANDLE, em->merged[3].view, VK_IMAGE_LAYOUT_GENERAL},
	    {VK_NULL_HANDLE, em->merged[4].view, VK_IMAGE_LAYOUT_GENERAL},
	};
	VkDescriptorBufferInfo args_bi = {em->draw_args.buffer, 0, sizeof(VkDrawIndirectCommand)};
	VkDescriptorBufferInfo list_bi = {em->draw_list.buffer, 0, list_bytes};
	VkWriteDescriptorSet ew[8];
	for (uint32_t b = 0; b < 6; ++b) {
		ew[b] = (VkWriteDescriptorSet){
		    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
		    .dstSet = em->emit_set,
		    .dstBinding = b,
		    .descriptorCount = 1,
		    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
		    .pImageInfo = &em_imgs[b],
		};
	}
	ew[6] = (VkWriteDescriptorSet){
	    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	    .dstSet = em->emit_set,
	    .dstBinding = 6,
	    .descriptorCount = 1,
	    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
	    .pBufferInfo = &args_bi,
	};
	ew[7] = (VkWriteDescriptorSet){
	    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	    .dstSet = em->emit_set,
	    .dstBinding = 7,
	    .descriptorCount = 1,
	    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
	    .pBufferInfo = &list_bi,
	};
	vk->vkUpdateDescriptorSets(vk->device, 8, ew, 0, NULL);

	// Bind this eye's mesh buffers + motion_field to both its primary warp set (warp_sets[eye][0])
	// and the other eye's opposite-eye warp set (warp_sets[1 - eye][1]).
	const VkImageUsageFlags m_cs = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
	ret = dm_image_init(vk, &em->motion_field, ext, VK_FORMAT_R16G16B16A16_SFLOAT,
	                    m_cs | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
	VK_CHK_AND_RET(ret, "dm_image_init(motion_field)");
	cmd_transition_general(vk, cmd, em->motion_field.image);
	VkClearColorValue zero_clear = {{0.0f, 0.0f, 0.0f, 0.0f}};
	VkImageSubresourceRange full_range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	vk->vkCmdClearColorImage(cmd, em->motion_field.image, VK_IMAGE_LAYOUT_GENERAL, &zero_clear, 1, &full_range);

	ret = dm_image_init(vk, &em->prev_luma, ext, VK_FORMAT_R16_SFLOAT,
	                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
	VK_CHK_AND_RET(ret, "dm_image_init(prev_luma)");
	cmd_transition_general(vk, cmd, em->prev_luma.image);

	// Keep the expensive patch search near 250 pixels per axis for a
	// 1000-wide depth mesh. Smaller meshes already have a cheap search.
	em->motion_levels = w >= 896 && h >= 896 ? DEPTH_MESH_MOTION_LEVELS : 3;
	VkExtent2D m_ext = ext;
	for (uint32_t l = 0; l < em->motion_levels; ++l) {
		ret = dm_image_init(vk, &em->curr_luma[l], m_ext, VK_FORMAT_R16_SFLOAT,
		                    m_cs | (l == 0 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0), VK_IMAGE_ASPECT_COLOR_BIT);
		VK_CHK_AND_RET(ret, "dm_image_init(curr_luma)");
		cmd_transition_general(vk, cmd, em->curr_luma[l].image);
		ret = dm_image_init(vk, &em->prev_valid[l], m_ext, VK_FORMAT_R16G16_SFLOAT,
		                    m_cs | (l == 0 ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0), VK_IMAGE_ASPECT_COLOR_BIT);
		VK_CHK_AND_RET(ret, "dm_image_init(prev_valid)");
		cmd_transition_general(vk, cmd, em->prev_valid[l].image);
		if (l >= em->motion_levels - 2) {
			uint32_t f = l - (em->motion_levels - 2);
			ret = dm_image_init(vk, &em->flow_lvl[f], m_ext, VK_FORMAT_R16G16B16A16_SFLOAT, m_cs,
			                    VK_IMAGE_ASPECT_COLOR_BIT);
			VK_CHK_AND_RET(ret, "dm_image_init(flow_lvl)");
			cmd_transition_general(vk, cmd, em->flow_lvl[f].image);
		}
		m_ext.width = (m_ext.width + 1) / 2;
		m_ext.height = (m_ext.height + 1) / 2;
		if (m_ext.width == 0) m_ext.width = 1;
		if (m_ext.height == 0) m_ext.height = 1;
	}

	ret = dm_image_init(vk, &em->prev_z, ext, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
	                    VK_IMAGE_ASPECT_DEPTH_BIT);
	VK_CHK_AND_RET(ret, "dm_image_init(prev_z)");
	VkImageView mr_atts[2] = {em->prev_valid[0].view, em->prev_z.view};
	VkFramebufferCreateInfo mr_fb = {
	    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
	    .renderPass = dm->motion_reproj_pass,
	    .attachmentCount = 2,
	    .pAttachments = mr_atts,
	    .width = w,
	    .height = h,
	    .layers = 1,
	};
	ret = vk->vkCreateFramebuffer(vk->device, &mr_fb, NULL, &em->prev_reproj_fb);
	VK_CHK_AND_RET(ret, "vkCreateFramebuffer(motion_reproj)");

	VkDescriptorImageInfo mf_info = {dm->linear_sampler, em->motion_field.view, VK_IMAGE_LAYOUT_GENERAL};
	for (uint32_t l = 0; l < DEPTH_MESH_MERGE_LEVELS; ++l) {
		VkDescriptorImageInfo in0 = {
		    VK_NULL_HANDLE, l == 0 ? em->corners.view : em->records[l - 1].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo in1 = {
		    VK_NULL_HANDLE, l == 0 ? em->sides.view : em->merged[l - 1].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo out0 = {VK_NULL_HANDLE, em->merged[l].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo out1 = {VK_NULL_HANDLE, em->records[l].view, VK_IMAGE_LAYOUT_GENERAL};
		VkWriteDescriptorSet mw[5] = {
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->merge_sets[l], 0, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &in0, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->merge_sets[l], 1, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &in1, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->merge_sets[l], 2, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &out0, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->merge_sets[l], 3, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &out1, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->merge_sets[l], 4, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &mf_info, NULL, NULL},
		};
		vk->vkUpdateDescriptorSets(vk->device, 5, mw, 0, NULL);
	}

	VkDescriptorImageInfo pl_info = {dm->linear_sampler, em->prev_luma.view, VK_IMAGE_LAYOUT_GENERAL};
	VkDescriptorBufferInfo cam_bi[2] = {{dm->motion_camera[0].buffer, 0, DEPTH_MESH_CAMERA_BYTES},
	                                    {dm->motion_camera[1].buffer, 0, DEPTH_MESH_CAMERA_BYTES}};
	VkDescriptorSet targets[3] = {dm->warp_sets[eye][0], dm->warp_sets[1 - eye][1], em->motion_reproj_set};
	for (uint32_t t = 0; t < 3; ++t) {
		VkWriteDescriptorSet ww[5] = {
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, targets[t], 1, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cor_info, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, targets[t], 2, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &sid_info, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, targets[t], 3, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &list_bi, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, targets[t], 4, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &mf_info, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, targets[t], 5, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &cam_bi[eye], NULL},
		};
		vk->vkUpdateDescriptorSets(vk->device, 5, ww, 0, NULL);
	}
	VkWriteDescriptorSet mr_b0 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_reproj_set, 0, 0, 1,
	                              VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &pl_info, NULL, NULL};
	vk->vkUpdateDescriptorSets(vk->device, 1, &mr_b0, 0, NULL);

	// Motion pyramid descriptor sets (l=0 binding 0 updated per frame with color_view).
	{
		VkDescriptorImageInfo pv0 = {dm->linear_sampler, em->prev_valid[0].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo cl0 = {VK_NULL_HANDLE, em->curr_luma[0].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo pv1 = {VK_NULL_HANDLE, em->prev_valid[1].view, VK_IMAGE_LAYOUT_GENERAL};
		VkWriteDescriptorSet pw[3] = {
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_pyr_sets[0], 1, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &pv0, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_pyr_sets[0], 2, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cl0, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_pyr_sets[0], 3, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &pv1, NULL, NULL},
		};
		vk->vkUpdateDescriptorSets(vk->device, 3, pw, 0, NULL);
	}
	for (uint32_t l = 1; l < em->motion_levels; ++l) {
		VkDescriptorImageInfo sc = {dm->linear_sampler, em->curr_luma[l - 1].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo sp = {dm->linear_sampler, em->prev_valid[l - 1].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo dc = {VK_NULL_HANDLE, em->curr_luma[l].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo dp = {VK_NULL_HANDLE, em->prev_valid[l].view, VK_IMAGE_LAYOUT_GENERAL};
		VkWriteDescriptorSet pw[4] = {
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_pyr_sets[l], 0, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sc, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_pyr_sets[l], 1, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sp, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_pyr_sets[l], 2, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dc, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_pyr_sets[l], 3, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dp, NULL, NULL},
		};
		vk->vkUpdateDescriptorSets(vk->device, 4, pw, 0, NULL);
	}

	// Search the two coarsest levels, refining flow_lvl[1] into flow_lvl[0].
	for (uint32_t f = 0; f < 2; ++f) {
		uint32_t pyr_l = em->motion_levels - 2 + f;
		VkDescriptorImageInfo cl = {dm->linear_sampler, em->curr_luma[pyr_l].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo pv = {dm->linear_sampler, em->prev_valid[pyr_l].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo cf = {dm->linear_sampler, em->flow_lvl[1 - f].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo of = {VK_NULL_HANDLE, em->flow_lvl[f].view, VK_IMAGE_LAYOUT_GENERAL};
		VkWriteDescriptorSet fw[6] = {
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_flow_sets[f], 0, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cl, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_flow_sets[f], 1, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &pv, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_flow_sets[f], 2, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cf, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_flow_sets[f], 3, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &of, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_flow_sets[f], 4, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &cam_bi[eye], NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_flow_sets[f], 5, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &inv_info, NULL, NULL},
		};
		vk->vkUpdateDescriptorSets(vk->device, 6, fw, 0, NULL);
	}

	// The movement of the whole view is found in the first eye, and applied to both.
	if (eye == 0) {
		uint32_t top = em->motion_levels - 1;
		VkDescriptorImageInfo images[5] = {
		    {dm->linear_sampler, em->curr_luma[top].view, VK_IMAGE_LAYOUT_GENERAL},
		    {dm->linear_sampler, em->prev_valid[top].view, VK_IMAGE_LAYOUT_GENERAL},
		    {dm->linear_sampler, em->curr_luma[top - 1].view, VK_IMAGE_LAYOUT_GENERAL},
		    {dm->linear_sampler, em->prev_valid[top - 1].view, VK_IMAGE_LAYOUT_GENERAL},
		    inv_info,
		};
		VkWriteDescriptorSet cw[7];
		for (uint32_t b = 0; b < 7; ++b) {
			cw[b] = (VkWriteDescriptorSet){
			    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			    .dstSet = dm->motion_camera_set,
			    .dstBinding = b,
			    .descriptorCount = 1,
			    .descriptorType = b < 4    ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
			                      : b == 4 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
			                               : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			    .pImageInfo = b < 5 ? &images[b] : NULL,
			    .pBufferInfo = b < 5 ? NULL : &cam_bi[b - 5],
			};
		}
		vk->vkUpdateDescriptorSets(vk->device, 7, cw, 0, NULL);
	}

	// Motion filter set: flow_lvl[0] + inv_depth -> motion_field.
	{
		VkDescriptorImageInfo rf = {dm->linear_sampler, em->flow_lvl[0].view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo mf_out = {VK_NULL_HANDLE, em->motion_field.view, VK_IMAGE_LAYOUT_GENERAL};
		VkWriteDescriptorSet flw[4] = {
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_filt_set, 0, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &rf, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_filt_set, 1, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &inv_info, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_filt_set, 2, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &mf_out, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->motion_filt_set, 3, 0, 1,
		     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &cam_bi[eye], NULL},
		};
		vk->vkUpdateDescriptorSets(vk->device, 4, flw, 0, NULL);
	}

	// Color-only ASW 1.0 descriptor sets.
	{
		VkWriteDescriptorSet cw[3] = {
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->asw_color_reproj_set, 0, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &pl_info, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->asw_color_reproj_set, 1, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &mf_info, NULL, NULL},
		    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, em->asw_color_final_set, 1, 0, 1,
		     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &mf_info, NULL, NULL},
		};
		vk->vkUpdateDescriptorSets(vk->device, 3, cw, 0, NULL);
	}

	em->mesh_w = w;
	em->mesh_h = h;
	em->cached_key.valid = false;
	return VK_SUCCESS;
}

static void
cmd_mem_barrier(struct vk_bundle *vk,
                VkCommandBuffer cmd,
                VkPipelineStageFlags src_stage,
                VkPipelineStageFlags dst_stage,
                VkAccessFlags src_access,
                VkAccessFlags dst_access)
{
	VkMemoryBarrier mb = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
	    .srcAccessMask = src_access,
	    .dstAccessMask = dst_access,
	};
	vk->vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 1, &mb, 0, NULL, 0, NULL);
}

static bool
pose_equal(const struct xrt_pose *a, const struct xrt_pose *b)
{
	return memcmp(a, b, sizeof(*a)) == 0;
}

static bool
ingest_key_matches(const struct dm_ingest_key *a, const struct dm_ingest_key *b)
{
	return a->valid && b->valid && a->depth_view == b->depth_view &&
	       memcmp(&a->depth_norm_rect, &b->depth_norm_rect, sizeof(a->depth_norm_rect)) == 0 &&
	       a->min_depth == b->min_depth && a->max_depth == b->max_depth && a->near_z == b->near_z &&
	       a->far_z == b->far_z && pose_equal(&a->src_pose, &b->src_pose) && a->mesh_w == b->mesh_w &&
	       a->mesh_h == b->mesh_h && a->decimation == b->decimation;
}

static void
fill_fov_tangents(const struct xrt_fov *fov, float out[4])
{
	out[0] = tanf(fov->angle_left);
	out[1] = tanf(fov->angle_right);
	out[2] = tanf(fov->angle_down);
	out[3] = tanf(fov->angle_up);
}

static void
fill_source_to_target(const struct xrt_pose *src_pose, const struct xrt_pose *dst_pose, float out_col_major[16])
{
	struct xrt_pose world_to_dst, src_to_dst;
	math_pose_invert(dst_pose, &world_to_dst);
	math_pose_transform(&world_to_dst, src_pose, &src_to_dst);

	struct xrt_vec3 scale = {1.0f, 1.0f, 1.0f};
	struct xrt_matrix_4x4 mat;
	math_matrix_4x4_model(&src_to_dst, &scale, &mat);
	memcpy(out_col_major, mat.v, sizeof(mat.v));
}

bool
render_depth_mesh_enabled(void)
{
	return debug_get_bool_option_depth_mesh();
}

bool
render_depth_mesh_asw_color_only_enabled(void)
{
	const char *v = getenv("XRT_COMPOSITOR_ASW_MOTION");
	return v != NULL &&
	       (strcmp(v, "1") == 0 || strcmp(v, "true") == 0 || strcmp(v, "on") == 0 || strcmp(v, "force") == 0);
}

bool
render_depth_mesh_asw_motion_enabled(void)
{
	if (render_depth_mesh_asw_color_only_enabled()) {
		return true;
	}
	const char *v = getenv("XRT_COMPOSITOR_ASW_MOTION");
	return v != NULL && (strcmp(v, "depth") == 0 || strcmp(v, "2") == 0);
}

static bool
render_depth_mesh_asw_forced(void)
{
	const char *v = getenv("XRT_COMPOSITOR_ASW_MOTION");
	if (v != NULL && strcmp(v, "force") == 0) {
		return true;
	}
	const char *p = getenv("U_PACING_APP_ASW_MODE");
	return p != NULL && strcmp(p, "force") == 0;
}

bool
render_depth_mesh_asw_motion_for_policy(uint32_t policy, bool has_depth)
{
	switch (policy) {
	case 1: return false;
	case 2: return has_depth;
	case 3:
	case 4: return true;
	default: return has_depth ? render_depth_mesh_asw_motion_enabled() : render_depth_mesh_asw_color_only_enabled();
	}
}

static bool
render_depth_mesh_asw_forced_for_policy(uint32_t policy)
{
	if (policy != 0) {
		return policy == 4;
	}
	return render_depth_mesh_asw_forced();
}

static void
fill_target_to_source_rot(const struct xrt_pose *src_pose, const struct xrt_pose *dst_pose, float out_col_major[16])
{
	struct xrt_pose src_rot = {.orientation = src_pose->orientation, .position = {0, 0, 0}};
	struct xrt_pose dst_rot = {.orientation = dst_pose->orientation, .position = {0, 0, 0}};
	fill_source_to_target(&dst_rot, &src_rot, out_col_major);
}

void
render_depth_mesh_fini(struct render_resources *r)
{
	if (r != NULL && r->depth_mesh != NULL) {
		dm_destroy(r->vk, r->depth_mesh);
		r->depth_mesh = NULL;
	}
}

VkImage
render_depth_mesh_get_output_image(const struct render_resources *r, uint32_t eye)
{
	if (r == NULL || r->depth_mesh == NULL || eye >= 2) {
		return VK_NULL_HANDLE;
	}
	return r->depth_mesh->out_color[eye].image;
}

VkFormat
render_depth_mesh_get_output_format(const struct render_resources *r)
{
	if (r == NULL || r->depth_mesh == NULL) {
		return VK_FORMAT_UNDEFINED;
	}
	return r->depth_mesh->color_format;
}

static float
motion_scale(const struct render_depth_mesh_input *in, const struct dm_eye_mesh *em, bool reused, int64_t target_ns)
{
	if (!em->has_motion || (in->source_display_ns > 0 && in->target_display_ns > 0 &&
	                        target_ns - in->source_display_ns > ASW_HISTORY_LIMIT_NS)) {
		return 0.0f;
	}
	if (in->extrapolate_scale > 0.0f) {
		return in->extrapolate_scale;
	}
	if (!reused || em->app_dt_ns <= 0 || target_ns <= em->curr_submit_ns) {
		return 0.0f;
	}
	return fminf(1.25f, (float)(target_ns - em->curr_submit_ns) / (float)em->app_dt_ns);
}

static bool
dm_run(struct render_resources *r,
       VkCommandBuffer cmd,
       const struct render_depth_mesh_input *in,
       VkImageView out_views[2])
{
	if (r == NULL || r->view_count != 2 || in == NULL) {
		return false;
	}
	bool has_depth = true;
	for (uint32_t i = 0; i < 2; ++i) {
		if (in->eyes[i].color_view == VK_NULL_HANDLE || in->eyes[i].target_extent.width == 0 ||
		    in->eyes[i].target_extent.height == 0) {
			return false;
		}
		if (in->eyes[i].depth_view == VK_NULL_HANDLE || in->eyes[i].depth_extent.width < 32 ||
		    in->eyes[i].depth_extent.height < 32) {
			has_depth = false;
		}
	}
	const bool depth_mesh_on = has_depth && render_depth_mesh_enabled();
	const bool asw_motion = render_depth_mesh_asw_motion_for_policy(in->asw_policy, has_depth);
	if (!depth_mesh_on && !asw_motion) {
		return false;
	}

	if (r->depth_mesh == NULL) {
		r->depth_mesh = U_TYPED_CALLOC(struct render_depth_mesh);
		if (r->depth_mesh == NULL) {
			return false;
		}
		if (dm_init_pipelines(r, r->depth_mesh) != VK_SUCCESS) {
			U_LOG_E("Depth mesh: failed to initialize Vulkan pipelines; falling back to rotation-only");
			r->depth_mesh->failed = true;
			return false;
		}
	}

	struct render_depth_mesh *dm = r->depth_mesh;
	if (dm->failed) {
		return false;
	}

	// Lazy activation: run only on reused frames or when head translation exceeds threshold.
	const bool timed = in->source_display_ns > 0 && in->target_display_ns > 0;
	const int64_t source_ns = timed ? in->source_display_ns : 0;
	// A static head and recycled image views do not imply a repeated submission.
	bool reused = dm->has_last_seen && source_ns == dm->last_source_ns && has_depth == dm->last_has_depth &&
	              dm->last_color_views[0] == in->eyes[0].color_view &&
	              dm->last_color_views[1] == in->eyes[1].color_view &&
	              dm->last_depth_views[0] == in->eyes[0].depth_view &&
	              dm->last_depth_views[1] == in->eyes[1].depth_view &&
	              pose_equal(&dm->last_src_poses[0], &in->eyes[0].src_pose) &&
	              pose_equal(&dm->last_src_poses[1], &in->eyes[1].src_pose);

	float max_trans = 0.0f;
	for (uint32_t i = 0; i < 2; ++i) {
		float dx = in->eyes[i].target_pose.position.x - in->eyes[i].src_pose.position.x;
		float dy = in->eyes[i].target_pose.position.y - in->eyes[i].src_pose.position.y;
		float dz = in->eyes[i].target_pose.position.z - in->eyes[i].src_pose.position.z;
		float d = sqrtf(dx * dx + dy * dy + dz * dz);
		if (d > max_trans) {
			max_trans = d;
		}
	}

	// Invalidate both the adaptive mesh and flow when switching sources or after a long pause.
	const bool discontinuity = dm->has_last_seen &&
	                           (has_depth != dm->last_has_depth || timed != (dm->last_source_ns > 0) ||
	                            (timed && !reused && (source_ns <= dm->last_source_ns ||
	                                                  source_ns - dm->last_source_ns > ASW_HISTORY_LIMIT_NS)));
	dm->last_source_ns = source_ns;
	dm->last_has_depth = has_depth;
	dm->has_last_seen = true;
	for (uint32_t i = 0; i < 2; ++i) {
		dm->last_color_views[i] = in->eyes[i].color_view;
		dm->last_depth_views[i] = in->eyes[i].depth_view;
		dm->last_src_poses[i] = in->eyes[i].src_pose;
	}

	// On-time zero-overhead gate: only keep ASW motion estimation warm when ASW is forced,
	// explicitly requested (extrapolate_scale > 0), or a frame was recently reused.
	if (asw_motion &&
	    (reused || in->extrapolate_scale > 0.0f || render_depth_mesh_asw_forced_for_policy(in->asw_policy))) {
		dm->asw_active_frames = 30;
	} else if (dm->asw_active_frames > 0) {
		dm->asw_active_frames--;
	}
	const bool run_asw_motion = asw_motion && (dm->asw_active_frames > 0);

	const float min_trans_m = debug_get_float_option_depth_mesh_min_translation_mm() * 0.001f;
	for (uint32_t i = 0; i < 2; ++i) {
		struct dm_eye_mesh *em = &dm->eyes[i];
		if (discontinuity || (!reused && !run_asw_motion)) {
			em->cached_key.valid = false;
		}
		if (discontinuity || !run_asw_motion) {
			em->has_prev_luma = false;
			em->has_motion = false;
			dm->motion_camera_valid = false;
			em->curr_submit_ns = 0;
			em->app_dt_ns = 0;
		}
		if (has_depth) {
			em->inv_depth_cleared = false;
		}
	}

	if (!run_asw_motion && (!depth_mesh_on || !has_depth || (!reused && max_trans < min_trans_m))) {
		return false;
	}

	struct vk_bundle *vk = r->vk;
	VkExtent2D target_ext = in->eyes[0].target_extent;
	if (dm_ensure_targets(vk, cmd, dm, target_ext) != VK_SUCCESS) {
		dm->failed = true;
		return false;
	}

	int64_t dec_opt = has_depth ? debug_get_num_option_depth_mesh_decimation() : 1;
	uint32_t decimation = dec_opt <= 1 ? 1 : dec_opt >= 4 ? 4 : (uint32_t)dec_opt;
	bool use_opposite = has_depth && debug_get_bool_option_depth_mesh_opposite_eye();

	if (!dm->logged_init) {
		dm->logged_init = true;
		U_LOG_I("Depth mesh active: target %ux%u (%s), decimation %u, opposite-eye %s, min-trans %.1f mm",
		        target_ext.width, target_ext.height,
		        dm->color_format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? "A2B10G10R10" : "RGBA16F", decimation,
		        use_opposite ? "on" : "off", min_trans_m * 1000.0f);
	}

	if (r->gpu_pass_timing) {
		vk->vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r->query_pool, 6);
	}

	// Stage 1: Per-eye ingest (skipped on cache hit for reused frames).
	// When ASW motion is enabled, Pass 0 runs BEFORE ingest while `em` still holds the
	// previous frame's adaptive mesh (or rotation-only ATW when !has_depth), then Passes 1-3
	// estimate residual flow after ingest.
	bool any_ingested = false;
	const int64_t sample_ns = timed ? source_ns : os_monotonic_get_ns();
	const int64_t target_ns = timed ? in->target_display_ns : sample_ns;
	for (uint32_t eye = 0; eye < 2; ++eye) {
		const struct render_depth_mesh_eye_input *e = &in->eyes[eye];
		uint32_t mw = has_depth ? ((e->depth_extent.width + decimation - 1) / decimation)
		                        : ((target_ext.width + 3) / 4);
		uint32_t mh = has_depth ? ((e->depth_extent.height + decimation - 1) / decimation)
		                        : ((target_ext.height + 3) / 4);
		if (mw < 32) mw = 32;
		if (mh < 32) mh = 32;
		if (dm_ensure_eye_mesh(vk, cmd, dm, eye, mw, mh) != VK_SUCCESS) {
			dm->failed = true;
			return false;
		}

		struct dm_eye_mesh *em = &dm->eyes[eye];
		if (!has_depth) {
			if (reused) {
				continue;
			}
			// Color-only ASW 1.0: clear inv_depth to -1.0 once so motion_filter skips depth edges.
			if (!em->inv_depth_cleared) {
				VkClearColorValue neg_one = {{-1.0f, -1.0f, -1.0f, -1.0f}};
				VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
				vk->vkCmdClearColorImage(cmd, em->inv_depth.image, VK_IMAGE_LAYOUT_GENERAL, &neg_one, 1,
				                         &rng);
				cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
				                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
				                VK_ACCESS_SHADER_READ_BIT);
				em->inv_depth_cleared = true;
			}

			bool can_estimate_motion = run_asw_motion && em->has_prev_luma;
			if (can_estimate_motion) {
				// Pass 0 (color-only): rotation-only ATW of prev_luma into current pose.
				VkViewport mvp = {0.0f, 0.0f, (float)mw, (float)mh, 0.0f, 1.0f};
				VkRect2D msc = {{0, 0}, {mw, mh}};
				VkClearValue mclears[2] = {0};
				VkRenderPassBeginInfo mrp = {
				    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
				    .renderPass = dm->motion_reproj_pass,
				    .framebuffer = em->prev_reproj_fb,
				    .renderArea = msc,
				    .clearValueCount = 2,
				    .pClearValues = mclears,
				};
				struct dm_warp_push mp;
				fill_target_to_source_rot(&em->prev_pose, &e->src_pose, mp.source_to_target);
				fill_fov_tangents(&em->prev_fov, mp.source_fov);
				fill_fov_tangents(&e->src_fov, mp.target_fov);
				mp.color_rect[0] = 0.0f;
				mp.color_rect[1] = 0.0f;
				mp.color_rect[2] = 1.0f;
				mp.color_rect[3] = 1.0f;
				mp.grid[0] = 0.0f; // alpha
				mp.grid[1] = 0.0f; // mode 0 = lumaValid
				mp.grid[2] = 1.0f / (float)mw;
				mp.grid[3] = 1.0f / (float)mh;
				vk->vkCmdBeginRenderPass(cmd, &mrp, VK_SUBPASS_CONTENTS_INLINE);
				vk->vkCmdSetViewport(cmd, 0, 1, &mvp);
				vk->vkCmdSetScissor(cmd, 0, 1, &msc);
				vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->asw_color_reproj_pipe);
				vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->asw_color_pl, 0,
				                            1, &em->asw_color_reproj_set, 0, NULL);
				vk->vkCmdPushConstants(cmd, dm->asw_color_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
				                       sizeof(mp), &mp);
				vk->vkCmdDraw(cmd, 3, 1, 0, 0);
				vk->vkCmdEndRenderPass(cmd);
				cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
				                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
			}

			// Passes 1-3: extract curr_luma, run residual flow, snapshot prev_luma.
			VkDescriptorImageInfo c_di = {
			    .sampler = e->color_sampler,
			    .imageView = e->color_view,
			    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			};
			VkWriteDescriptorSet c_w = {
			    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			    .dstSet = em->motion_pyr_sets[0],
			    .dstBinding = 0,
			    .descriptorCount = 1,
			    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			    .pImageInfo = &c_di,
			};
			vk->vkUpdateDescriptorSets(vk->device, 1, &c_w, 0, NULL);

			vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->motion_pyr_pipe);
			struct dm_motion_pyr_push pp0 = {
			    .color_rect = {e->color_norm_rect.x, e->color_norm_rect.y, e->color_norm_rect.w,
			                   e->color_norm_rect.h},
			    .dst_size = {(int32_t)mw, (int32_t)mh},
			    .src_size = {(int32_t)mw, (int32_t)mh},
			    .mode = 0,
			    .pad = 0,
			};
			vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->motion_pyr_pl, 0, 1,
			                            &em->motion_pyr_sets[0], 0, NULL);
			vk->vkCmdPushConstants(cmd, dm->motion_pyr_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pp0),
			                       &pp0);
			vk->vkCmdDispatch(cmd, (mw + 7) / 8, (mh + 7) / 8, 1);
			cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			                VK_ACCESS_SHADER_WRITE_BIT,
			                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);

			if (can_estimate_motion) {
				for (uint32_t l = 1; l < em->motion_levels; ++l) {
					struct dm_motion_pyr_push ppl = {
					    .dst_size = {(int32_t)em->curr_luma[l].extent.width,
					                 (int32_t)em->curr_luma[l].extent.height},
					    .src_size = {(int32_t)em->curr_luma[l - 1].extent.width,
					                 (int32_t)em->curr_luma[l - 1].extent.height},
					    .mode = 1,
					    .pad = 0,
					};
					vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
					                            dm->motion_pyr_pl, 0, 1, &em->motion_pyr_sets[l], 0,
					                            NULL);
					vk->vkCmdPushConstants(cmd, dm->motion_pyr_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0,
					                       sizeof(ppl), &ppl);
					vk->vkCmdDispatch(cmd, (em->curr_luma[l].extent.width + 7) / 8,
					                  (em->curr_luma[l].extent.height + 7) / 8, 1);
					cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
					                VK_ACCESS_SHADER_READ_BIT);
				}
				vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->motion_flow_pipe);
				const int32_t radii[2] = {1, 3};
				const float margins[2] = {0.012f, 0.015f};
				for (int32_t f = 1; f >= 0; --f) {
					uint32_t fw = em->flow_lvl[f].extent.width;
					uint32_t fh = em->flow_lvl[f].extent.height;
					struct dm_motion_flow_push fp = {
					    .size = {(int32_t)fw, (int32_t)fh},
					    .coarse_size = {f == 0 ? (int32_t)em->flow_lvl[1].extent.width : 0,
					                    f == 0 ? (int32_t)em->flow_lvl[1].extent.height : 0},
					    .search_radius = radii[f],
					    .has_coarse = (f == 0) ? 1 : 0,
					    .is_final = (f == 0) ? 1 : 0,
					    .zero_margin = margins[f],
					};
					vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
					                            dm->motion_flow_pl, 0, 1, &em->motion_flow_sets[f], 0,
					                            NULL);
					vk->vkCmdPushConstants(cmd, dm->motion_flow_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0,
					                       sizeof(fp), &fp);
					vk->vkCmdDispatch(cmd, (fw + 7) / 8, (fh + 7) / 8, 1);
					cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
					                VK_ACCESS_SHADER_READ_BIT);
				}
				vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->motion_filt_pipe);
				struct dm_motion_filt_push flp = {
				    .size = {(int32_t)mw, (int32_t)mh},
				    .depth_rel_tol = 0.08f,
				    .dyn_thresh_lo = 0.002f,
				    .dyn_thresh_hi = 0.008f,
				};
				vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->motion_filt_pl, 0,
				                            1, &em->motion_filt_set, 0, NULL);
				vk->vkCmdPushConstants(cmd, dm->motion_filt_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0,
				                       sizeof(flp), &flp);
				vk->vkCmdDispatch(cmd, (mw + 7) / 8, (mh + 7) / 8, 1);
				cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
				                VK_ACCESS_SHADER_READ_BIT);
				em->has_motion = true;
			}

			VkImageCopy cp = {
			    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
			    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
			    .extent = {mw, mh, 1},
			};
			vk->vkCmdCopyImage(cmd, em->curr_luma[0].image, VK_IMAGE_LAYOUT_GENERAL, em->prev_luma.image,
			                   VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
			em->prev_pose = e->src_pose;
			em->prev_fov = e->src_fov;
			if (em->curr_submit_ns > 0 && sample_ns > em->curr_submit_ns) {
				em->app_dt_ns = sample_ns - em->curr_submit_ns;
			}
			em->curr_submit_ns = sample_ns;
			em->has_prev_luma = true;
			continue;
		}

		struct dm_ingest_key key = {
		    .valid = true,
		    .depth_view = e->depth_view,
		    .depth_norm_rect = e->depth_norm_rect,
		    .min_depth = e->depth_data.min_depth,
		    .max_depth = e->depth_data.max_depth,
		    .near_z = e->depth_data.near_z,
		    .far_z = e->depth_data.far_z,
		    .src_pose = e->src_pose,
		    .mesh_w = mw,
		    .mesh_h = mh,
		    .decimation = decimation,
		};

		if (reused && ingest_key_matches(&em->cached_key, &key)) {
			continue;
		}

		// Pass 0 (ASW): warp previous frame's intact adaptive mesh + prev_luma into current pose.
		bool can_estimate_motion = run_asw_motion && em->has_prev_luma && em->cached_key.valid;
		if (can_estimate_motion) {
			VkViewport mvp = {0.0f, 0.0f, (float)mw, (float)mh, 0.0f, 1.0f};
			VkRect2D msc = {{0, 0}, {mw, mh}};
			VkClearValue mclears[2] = {0};
			VkRenderPassBeginInfo mrp = {
			    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
			    .renderPass = dm->motion_reproj_pass,
			    .framebuffer = em->prev_reproj_fb,
			    .renderArea = msc,
			    .clearValueCount = 2,
			    .pClearValues = mclears,
			};
			struct dm_warp_push mp;
			fill_source_to_target(&em->prev_pose, &e->src_pose, mp.source_to_target);
			fill_fov_tangents(&em->prev_fov, mp.source_fov);
			fill_fov_tangents(&e->src_fov, mp.target_fov);
			mp.color_rect[0] = 0.0f;
			mp.color_rect[1] = 0.0f;
			mp.color_rect[2] = 1.0f;
			mp.color_rect[3] = 1.0f;
			mp.grid[0] = (float)mw;
			mp.grid[1] = (float)mh;
			mp.grid[2] = 0.05f;
			mp.grid[3] = 0.0f;
			vk->vkCmdBeginRenderPass(cmd, &mrp, VK_SUBPASS_CONTENTS_INLINE);
			vk->vkCmdSetViewport(cmd, 0, 1, &mvp);
			vk->vkCmdSetScissor(cmd, 0, 1, &msc);
			vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->motion_reproj_pipe);
			vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->warp_pl, 0, 1,
			                            &em->motion_reproj_set, 0, NULL);
			vk->vkCmdPushConstants(cmd, dm->warp_pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			                       0, sizeof(mp), &mp);
			dm->cmd_draw_indirect(cmd, em->draw_args.buffer, 0, 1, sizeof(VkDrawIndirectCommand));
			vk->vkCmdEndRenderPass(cmd);
			cmd_mem_barrier(vk, cmd,
			                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
			                    VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
			                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			                VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
			                VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
		}

		em->cached_key = key;
		any_ingested = true;

		// Bind current raw depth image view.
		VkDescriptorImageInfo raw_di = {
		    .sampler = e->depth_sampler,
		    .imageView = e->depth_view,
		    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		};
		VkWriteDescriptorSet raw_w = {
		    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
		    .dstSet = em->ingest_set,
		    .dstBinding = 0,
		    .descriptorCount = 1,
		    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		    .pImageInfo = &raw_di,
		};
		vk->vkUpdateDescriptorSets(vk->device, 1, &raw_w, 0, NULL);

		// Reset draw indirect command (vertexCount=4, instanceCount=0).
		VkDrawIndirectCommand init_cmd = {4, 0, 0, 0};
		dm->cmd_update_buffer(cmd, em->draw_args.buffer, 0, sizeof(init_cmd), &init_cmd);
		cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

		// Ingest compute pass.
		float range = e->depth_data.max_depth - e->depth_data.min_depth;
		float inv_near = (e->depth_data.near_z > 0.0f) ? (1.0f / e->depth_data.near_z) : 0.0f;
		float inv_far = (isinf(e->depth_data.far_z) || e->depth_data.far_z <= 0.0f)
		                    ? 0.0f
		                    : (1.0f / e->depth_data.far_z);
		struct dm_ingest_push ip = {
		    .depth_rect = {e->depth_norm_rect.x, e->depth_norm_rect.y, e->depth_norm_rect.w,
		                   e->depth_norm_rect.h},
		    .depth_range = {inv_near, inv_far, e->depth_data.min_depth, range > 0.0f ? (1.0f / range) : 0.0f},
		    .thresholds = {0.06f, 0.03f, 0.50f, 0.0f},
		    .dims = {(int32_t)mw, (int32_t)mh, (int32_t)decimation, 0},
		};
		vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->ingest_pipe);
		vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->ingest_pl, 0, 1, &em->ingest_set,
		                            0, NULL);
		vk->vkCmdPushConstants(cmd, dm->ingest_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ip), &ip);
		vk->vkCmdDispatch(cmd, (mw + 15) / 16, (mh + 15) / 16, 1);

		// Passes 1-3 (ASW): extract curr_luma, run residual flow when previous frame existed, save prev_luma.
		if (run_asw_motion) {
			VkDescriptorImageInfo c_di = {
			    .sampler = e->color_sampler,
			    .imageView = e->color_view,
			    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			};
			VkWriteDescriptorSet c_w = {
			    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			    .dstSet = em->motion_pyr_sets[0],
			    .dstBinding = 0,
			    .descriptorCount = 1,
			    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			    .pImageInfo = &c_di,
			};
			vk->vkUpdateDescriptorSets(vk->device, 1, &c_w, 0, NULL);

			vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->motion_pyr_pipe);
			struct dm_motion_pyr_push pp0 = {
			    .color_rect = {e->color_norm_rect.x, e->color_norm_rect.y, e->color_norm_rect.w,
			                   e->color_norm_rect.h},
			    .dst_size = {(int32_t)mw, (int32_t)mh},
			    .src_size = {(int32_t)mw, (int32_t)mh},
			    .mode = 0,
			    .pad = 0,
			};
			vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->motion_pyr_pl, 0, 1,
			                            &em->motion_pyr_sets[0], 0, NULL);
			vk->vkCmdPushConstants(cmd, dm->motion_pyr_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pp0), &pp0);
			vk->vkCmdDispatch(cmd, (mw + 7) / 8, (mh + 7) / 8, 1);
			cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);

			if (can_estimate_motion) {
				for (uint32_t l = 1; l < em->motion_levels; ++l) {
					struct dm_motion_pyr_push ppl = {
					    .dst_size = {(int32_t)em->curr_luma[l].extent.width,
					                 (int32_t)em->curr_luma[l].extent.height},
					    .src_size = {(int32_t)em->curr_luma[l - 1].extent.width,
					                 (int32_t)em->curr_luma[l - 1].extent.height},
					    .mode = 1,
					    .pad = 0,
					};
					vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
					                            dm->motion_pyr_pl, 0, 1, &em->motion_pyr_sets[l], 0,
					                            NULL);
					vk->vkCmdPushConstants(cmd, dm->motion_pyr_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0,
					                       sizeof(ppl), &ppl);
					vk->vkCmdDispatch(cmd, (em->curr_luma[l].extent.width + 7) / 8,
					                  (em->curr_luma[l].extent.height + 7) / 8, 1);
					cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
					                VK_ACCESS_SHADER_READ_BIT);
				}

				if (eye == 0) {
					const struct xrt_pose *other = &in->eyes[1].src_pose;
					struct xrt_pose world_to_other, eye_to_other;
					math_pose_invert(other, &world_to_other);
					math_pose_transform(&world_to_other, &e->src_pose, &eye_to_other);
					struct dm_motion_camera_push cp = {
					    .eye_turn = {eye_to_other.orientation.x, eye_to_other.orientation.y,
					                 eye_to_other.orientation.z, eye_to_other.orientation.w},
					    .eye_shift = {eye_to_other.position.x, eye_to_other.position.y,
					                  eye_to_other.position.z,
					                  dm->motion_camera_valid ? 1.0f : 0.0f},
					};
					fill_fov_tangents(&e->src_fov, cp.fov);
					vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
					                      dm->motion_camera_pipe);
					vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
					                            dm->motion_camera_pl, 0, 1, &dm->motion_camera_set,
					                            0, NULL);
					vk->vkCmdPushConstants(cmd, dm->motion_camera_pl, VK_SHADER_STAGE_COMPUTE_BIT,
					                       0, sizeof(cp), &cp);
					vk->vkCmdDispatch(cmd, 1, 1, 1);
					dm->motion_camera_valid = true;
					cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
				}

				vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->motion_flow_pipe);
				const int32_t radii[2] = {1, 3};
				const float margins[2] = {0.012f, 0.015f};
				for (int32_t f = 1; f >= 0; --f) {
					uint32_t fw = em->flow_lvl[f].extent.width;
					uint32_t fh = em->flow_lvl[f].extent.height;
					struct dm_motion_flow_push fp = {
					    .size = {(int32_t)fw, (int32_t)fh},
					    .coarse_size = {f == 0 ? (int32_t)em->flow_lvl[1].extent.width : 0,
					                    f == 0 ? (int32_t)em->flow_lvl[1].extent.height : 0},
					    .search_radius = radii[f],
					    .has_coarse = (f == 0) ? 1 : 0,
					    .is_final = (f == 0) ? 1 : 0,
					    .zero_margin = margins[f],
					    .use_camera = dm->motion_camera_valid,
					};
					fill_fov_tangents(&e->src_fov, fp.fov);
					vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
					                            dm->motion_flow_pl, 0, 1, &em->motion_flow_sets[f], 0,
					                            NULL);
					vk->vkCmdPushConstants(cmd, dm->motion_flow_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0,
					                       sizeof(fp), &fp);
					vk->vkCmdDispatch(cmd, (fw + 7) / 8, (fh + 7) / 8, 1);
					cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
					                VK_ACCESS_SHADER_READ_BIT);
				}

				vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->motion_filt_pipe);
				struct dm_motion_filt_push flp = {
				    .size = {(int32_t)mw, (int32_t)mh},
				    .depth_rel_tol = 0.08f,
				    .dyn_thresh_lo = 0.002f,
				    .dyn_thresh_hi = 0.008f,
				    .use_camera = dm->motion_camera_valid,
				};
				vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->motion_filt_pl, 0,
				                            1, &em->motion_filt_set, 0, NULL);
				vk->vkCmdPushConstants(cmd, dm->motion_filt_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0,
				                       sizeof(flp), &flp);
				vk->vkCmdDispatch(cmd, (mw + 7) / 8, (mh + 7) / 8, 1);
				em->has_motion = true;
			}

			// Snapshot curr_luma[0] -> prev_luma for next fresh frame.
			VkImageCopy cp = {
			    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
			    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
			    .extent = {mw, mh, 1},
			};
			vk->vkCmdCopyImage(cmd, em->curr_luma[0].image, VK_IMAGE_LAYOUT_GENERAL, em->prev_luma.image,
			                   VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
			em->prev_pose = e->src_pose;
			em->prev_fov = e->src_fov;
			if (em->curr_submit_ns > 0 && sample_ns > em->curr_submit_ns) {
				em->app_dt_ns = sample_ns - em->curr_submit_ns;
			}
			em->curr_submit_ns = sample_ns;
			em->has_prev_luma = true;
		}

		// Adaptive merge passes (levels 1..5).
		vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->merge_pipe);
		for (uint32_t l = 0; l < DEPTH_MESH_MERGE_LEVELS; ++l) {
			cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
			                VK_ACCESS_SHADER_READ_BIT);
			uint32_t bw = mw >> (l + 1);
			uint32_t bh = mh >> (l + 1);
			if (bw == 0 || bh == 0) {
				continue;
			}
			struct dm_merge_push mp = {
			    .out_size = {(int32_t)bw, (int32_t)bh},
			    .level = (int32_t)(l + 1),
			    .rel_tol = 0.002f,
			    .check_motion = can_estimate_motion,
			};
			vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->merge_pl, 0, 1,
			                            &em->merge_sets[l], 0, NULL);
			vk->vkCmdPushConstants(cmd, dm->merge_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(mp), &mp);
			vk->vkCmdDispatch(cmd, (bw + 15) / 16, (bh + 15) / 16, 1);
		}

		// Compact adaptive draw list.
		cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
		struct dm_emit_push ep = {
		    .size = {(int32_t)mw, (int32_t)mh},
		    .levels = DEPTH_MESH_MERGE_LEVELS,
		    .pad = 0,
		};
		vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->emit_pipe);
		vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->emit_pl, 0, 1, &em->emit_set, 0,
		                            NULL);
		vk->vkCmdPushConstants(cmd, dm->emit_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ep), &ep);
		vk->vkCmdDispatch(cmd, (((mw + 1) / 2) + 15) / 16, (((mh + 1) / 2) + 15) / 16, 1);
	}

	// Both eyes must have usable history before advancing the scene.
	const float alpha = fminf(motion_scale(in, &dm->eyes[0], reused, target_ns),
	                          motion_scale(in, &dm->eyes[1], reused, target_ns));
	if (r->gpu_pass_timing) {
		vk->vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r->query_pool, 7);
		r->gpu_mesh_mode = run_asw_motion ? (has_depth ? 3 : 2) : 1;
		r->gpu_mesh_reused = reused;
		r->gpu_mesh_scale = alpha;
	}

	// Color-only ASW 1.0: on fresh frames (unless explicit extrapolate_scale > 0), return false so
	// Monado's direct distortion renders the fresh frame untouched with zero extra resample.
	if (!has_depth) {
		if (alpha <= 0.0f) {
			return false;
		}
		VkViewport vp = {0.0f, 0.0f, (float)target_ext.width, (float)target_ext.height, 0.0f, 1.0f};
		VkRect2D scissor = {{0, 0}, target_ext};
		VkClearValue clears[2] = {0};
		for (uint32_t eye = 0; eye < 2; ++eye) {
			const struct render_depth_mesh_eye_input *te = &in->eyes[eye];
			struct dm_eye_mesh *em = &dm->eyes[eye];
			VkDescriptorImageInfo ci = {
			    .sampler = te->color_sampler,
			    .imageView = te->color_view,
			    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			};
			VkWriteDescriptorSet cw = {
			    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			    .dstSet = em->asw_color_final_set,
			    .dstBinding = 0,
			    .descriptorCount = 1,
			    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			    .pImageInfo = &ci,
			};
			vk->vkUpdateDescriptorSets(vk->device, 1, &cw, 0, NULL);

			struct dm_warp_push cp;
			fill_target_to_source_rot(&te->src_pose, &te->target_pose, cp.source_to_target);
			fill_fov_tangents(&te->src_fov, cp.source_fov);
			fill_fov_tangents(&te->target_fov, cp.target_fov);
			cp.color_rect[0] = te->color_norm_rect.x;
			cp.color_rect[1] = te->color_norm_rect.y;
			cp.color_rect[2] = te->color_norm_rect.w;
			cp.color_rect[3] = te->color_norm_rect.h;
			cp.grid[0] = alpha;
			cp.grid[1] = 1.0f; // mode 1 = color ATW+ASW
			cp.grid[2] = 1.0f / (float)target_ext.width;
			cp.grid[3] = 1.0f / (float)target_ext.height;

			VkRenderPassBeginInfo rp_bi = {
			    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
			    .renderPass = dm->render_pass,
			    .framebuffer = dm->framebuffers[eye],
			    .renderArea = scissor,
			    .clearValueCount = 2,
			    .pClearValues = clears,
			};
			vk->vkCmdBeginRenderPass(cmd, &rp_bi, VK_SUBPASS_CONTENTS_INLINE);
			vk->vkCmdSetViewport(cmd, 0, 1, &vp);
			vk->vkCmdSetScissor(cmd, 0, 1, &scissor);
			vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->asw_color_final_pipe);
			vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->asw_color_pl, 0, 1,
			                            &em->asw_color_final_set, 0, NULL);
			vk->vkCmdPushConstants(cmd, dm->asw_color_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(cp), &cp);
			vk->vkCmdDraw(cmd, 3, 1, 0, 0);
			vk->vkCmdEndRenderPass(cmd);
			out_views[eye] = dm->out_color[eye].view;
		}
		return true;
	}

	if (any_ingested) {
		// Publish the cached mesh and luma even when the first draw will be on a later submission.
		cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		                VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
		                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		                VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
		                VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT);
	}

	// Warming history should not force a second resampling pass on fresh
	// frames. Leave small translations to the normal distortion path.
	if (!reused && alpha == 0.0f && max_trans < min_trans_m) {
		return false;
	}

	// Update colour sampler descriptors for primary & opposite-eye warp draws.
	for (uint32_t eye = 0; eye < 2; ++eye) {
		for (uint32_t s = 0; s < 2; ++s) {
			uint32_t src_eye = (s == 0) ? eye : (1 - eye);
			VkDescriptorImageInfo ci = {
			    .sampler = in->eyes[src_eye].color_sampler,
			    .imageView = in->eyes[src_eye].color_view,
			    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			};
			VkWriteDescriptorSet cw = {
			    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			    .dstSet = dm->warp_sets[eye][s],
			    .dstBinding = 0,
			    .descriptorCount = 1,
			    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			    .pImageInfo = &ci,
			};
			vk->vkUpdateDescriptorSets(vk->device, 1, &cw, 0, NULL);
		}
	}

	// Stage 2: Single-pass stencil-masked warp per eye.
	VkViewport vp = {0.0f, 0.0f, (float)target_ext.width, (float)target_ext.height, 0.0f, 1.0f};
	VkRect2D scissor = {{0, 0}, target_ext};
	VkClearValue clears[2] = {0}; // Color (0,0,0,0), Depth 0.0 (reversed-Z far), Stencil 0.

	for (uint32_t eye = 0; eye < 2; ++eye) {
		const struct render_depth_mesh_eye_input *te = &in->eyes[eye];
		VkRenderPassBeginInfo rp_bi = {
		    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
		    .renderPass = dm->render_pass,
		    .framebuffer = dm->framebuffers[eye],
		    .renderArea = scissor,
		    .clearValueCount = 2,
		    .pClearValues = clears,
		};
		vk->vkCmdBeginRenderPass(cmd, &rp_bi, VK_SUBPASS_CONTENTS_INLINE);
		vk->vkCmdSetViewport(cmd, 0, 1, &vp);
		vk->vkCmdSetScissor(cmd, 0, 1, &scissor);

		// Draw 1: Primary adaptive mesh (writes stencil bit 0).
		struct dm_warp_push wp;
		fill_source_to_target(&te->src_pose, &te->target_pose, wp.source_to_target);
		fill_fov_tangents(&te->src_fov, wp.source_fov);
		fill_fov_tangents(&te->target_fov, wp.target_fov);
		wp.color_rect[0] = te->color_norm_rect.x;
		wp.color_rect[1] = te->color_norm_rect.y;
		wp.color_rect[2] = te->color_norm_rect.w;
		wp.color_rect[3] = te->color_norm_rect.h;
		wp.grid[0] = (float)dm->eyes[eye].mesh_w;
		wp.grid[1] = (float)dm->eyes[eye].mesh_h;
		wp.grid[2] = 0.05f; // reversed-Z near plane (5 cm)
		wp.grid[3] = alpha;

		vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->primary_pipe);
		vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->warp_pl, 0, 1,
		                            &dm->warp_sets[eye][0], 0, NULL);
		vk->vkCmdPushConstants(cmd, dm->warp_pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
		                       sizeof(wp), &wp);
		dm->cmd_draw_indirect(cmd, dm->eyes[eye].draw_args.buffer, 0, 1, sizeof(VkDrawIndirectCommand));

		// Draw 2: Unvalidated opposite-eye adaptive mesh into primary holes (stencil bit 0 == 0, sets bit 1).
		if (use_opposite) {
			uint32_t opp = 1 - eye;
			const struct render_depth_mesh_eye_input *oe = &in->eyes[opp];
			struct dm_warp_push owp;
			fill_source_to_target(&oe->src_pose, &te->target_pose, owp.source_to_target);
			fill_fov_tangents(&oe->src_fov, owp.source_fov);
			fill_fov_tangents(&te->target_fov, owp.target_fov);
			owp.color_rect[0] = oe->color_norm_rect.x;
			owp.color_rect[1] = oe->color_norm_rect.y;
			owp.color_rect[2] = oe->color_norm_rect.w;
			owp.color_rect[3] = oe->color_norm_rect.h;
			owp.grid[0] = (float)dm->eyes[opp].mesh_w;
			owp.grid[1] = (float)dm->eyes[opp].mesh_h;
			owp.grid[2] = 0.05f;
			owp.grid[3] = -alpha;

			vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->opposite_pipe);
			vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->warp_pl, 0, 1,
			                            &dm->warp_sets[eye][1], 0, NULL);
			vk->vkCmdPushConstants(cmd, dm->warp_pl,
			                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(owp), &owp);
			dm->cmd_draw_indirect(cmd, dm->eyes[opp].draw_args.buffer, 0, 1, sizeof(VkDrawIndirectCommand));
		}

		vk->vkCmdEndRenderPass(cmd);

		// Stage 2b: O(1) 6-level farthest-depth mip pyramid (keeps only farthest background).
		vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->fill_down_pipe);
		VkExtent2D prev_ext = target_ext;
		for (uint32_t l = 0; l < DEPTH_MESH_FILL_LEVELS; ++l) {
			if (l > 0) {
				cmd_mem_barrier(vk, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
				                VK_ACCESS_SHADER_READ_BIT);
			}
			VkExtent2D dst_ext = dm->fill_pyr[l].extent;
			struct dm_fill_down_push fdp = {
			    .src_size = {(int32_t)prev_ext.width, (int32_t)prev_ext.height},
			    .dst_size = {(int32_t)dst_ext.width, (int32_t)dst_ext.height},
			    .level = (int32_t)l,
			};
			VkDescriptorSet ds = (l == 0) ? dm->fill_down_l0_sets[eye] : dm->fill_down_next_sets[l - 1];
			vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dm->fill_down_pl, 0, 1, &ds, 0,
			                            NULL);
			vk->vkCmdPushConstants(cmd, dm->fill_down_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fdp), &fdp);
			vk->vkCmdDispatch(cmd, (dst_ext.width + 15) / 16, (dst_ext.height + 15) / 16, 1);
			prev_ext = dst_ext;
		}

		// Stage 2c: Stencil-masked O(1) background fill-up (runs ONLY where stencil & 0x03 == 0).
		VkRenderPassBeginInfo fill_rp_bi = {
		    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
		    .renderPass = dm->fill_render_pass,
		    .framebuffer = dm->fill_framebuffers[eye],
		    .renderArea = scissor,
		    .clearValueCount = 0,
		    .pClearValues = NULL,
		};
		vk->vkCmdBeginRenderPass(cmd, &fill_rp_bi, VK_SUBPASS_CONTENTS_INLINE);
		vk->vkCmdSetViewport(cmd, 0, 1, &vp);
		vk->vkCmdSetScissor(cmd, 0, 1, &scissor);
		vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->fill_up_pipe);
		vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dm->fill_up_pl, 0, 1,
		                            &dm->fill_up_set, 0, NULL);
		vk->vkCmdDraw(cmd, 3, 1, 0, 0);
		vk->vkCmdEndRenderPass(cmd);

		out_views[eye] = dm->out_color[eye].view;
	}

	return true;
}

bool
render_depth_mesh_run(struct render_resources *r,
                      VkCommandBuffer cmd,
                      const struct render_depth_mesh_input *in,
                      VkImageView out_views[2])
{
	bool warped = dm_run(r, cmd, in, out_views);
	if (r != NULL && r->gpu_pass_timing && r->gpu_mesh_mode != 0) {
		r->vk->vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r->query_pool, 8);
	}
	return warped;
}
