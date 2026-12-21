// Copyright 2019-2023, Collabora, Ltd.
// Copyright 2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Shared resources for rendering.
 * @author Lubosz Sarnecki <lubosz.sarnecki@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup aux_render
 */

#include "xrt/xrt_device.h"

#include "math/m_api.h"
#include "math/m_matrix_2x2.h"
#include "math/m_vec2.h"

#include "vk/vk_mini_helpers.h"

#include "render/render_depth_mesh.h"
#include "render/render_interface.h"
#include "util/u_debug.h"
#include "util/u_logging.h"

#include "cache/render_compute_pipeline_cache.h"
#include "cache/render_shader_specialization_helpers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef XRT_OS_OSX
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef XRT_OS_OSX
DEBUG_GET_ONCE_BOOL_OPTION(macos_quad_bounds, "XRT_MACOS_COMPOSITOR_QUAD_BOUNDS", false)
DEBUG_GET_ONCE_BOOL_OPTION(macos_common_layers, "XRT_MACOS_COMPOSITOR_COMMON_LAYERS", false)
DEBUG_GET_ONCE_BOOL_OPTION(macos_gpu_pass_timing, "XRT_MACOS_GPU_PASS_TIMING", false)
DEBUG_GET_ONCE_BOOL_OPTION(log_apple_samples, "XRT_COMPOSITOR_LOG_APPLE_SAMPLES", false)
#endif

// Distortion pass source filter: "bilinear" (default), "catmull-rom" or "catmull-rom-green".
DEBUG_GET_ONCE_OPTION(source_filter, "XRT_COMPOSITOR_SOURCE_FILTER", NULL)


/*
 *
 * Gfx shared
 *
 */

XRT_CHECK_RESULT static VkResult
create_gfx_ubo_and_src_descriptor_set_layout(struct vk_bundle *vk,
                                             uint32_t ubo_binding,
                                             uint32_t src_binding,
                                             uint32_t src_count,
                                             uint32_t foveation_binding,
                                             VkDescriptorSetLayout *out_descriptor_set_layout)
{
	VkResult ret;

	VkDescriptorSetLayoutBinding set_layout_bindings[3] = {
	    {
	        .binding = src_binding,
	        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	        .descriptorCount = src_count,
	        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
	    },
	    {
	        .binding = ubo_binding,
	        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
	        .descriptorCount = 1,
	        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
	    },
	    {
	        // Foveation map of the source, see render_gfx_foveation_ubo_data.
	        .binding = foveation_binding,
	        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
	        .descriptorCount = 1,
	        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
	    },
	};

	VkDescriptorSetLayoutCreateInfo set_layout_info = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
	    .bindingCount = ARRAY_SIZE(set_layout_bindings),
	    .pBindings = set_layout_bindings,
	};

	VkDescriptorSetLayout descriptor_set_layout = VK_NULL_HANDLE;
	ret = vk->vkCreateDescriptorSetLayout(vk->device,              //
	                                      &set_layout_info,        //
	                                      NULL,                    //
	                                      &descriptor_set_layout); //
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout");

	*out_descriptor_set_layout = descriptor_set_layout;

	return VK_SUCCESS;
}


/*
 *
 * Mesh
 *
 */

XRT_CHECK_RESULT static bool
init_mesh_vertex_buffers(struct vk_bundle *vk,
                         struct render_buffer *vbo,
                         struct render_buffer *ibo,
                         uint32_t vertex_count,
                         uint32_t stride,
                         void *vertices,
                         uint32_t index_counts,
                         void *indices)
{
	VkResult ret;

	// Using the same flags for all vbos.
	VkBufferUsageFlags vbo_usage_flags = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
	VkBufferUsageFlags ibo_usage_flags = VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
	VkMemoryPropertyFlags memory_property_flags =
	    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;

	// Distortion vbo and ibo sizes.
	VkDeviceSize vbo_size = stride * vertex_count;
	VkDeviceSize ibo_size = sizeof(int) * index_counts;


	// Don't create vbo if size is zero.
	if (vbo_size == 0) {
		return true;
	}

	ret = render_buffer_init(  //
	    vk,                    // vk_bundle
	    vbo,                   // buffer
	    vbo_usage_flags,       // usage_flags
	    memory_property_flags, // memory_property_flags
	    vbo_size);             // size
	VK_CHK_WITH_RET(ret, "render_buffer_init", false);
	VK_NAME_BUFFER(vk, vbo->buffer, "mesh vbo");

	ret = render_buffer_write( //
	    vk,                    // vk_bundle
	    vbo,                   // buffer
	    vertices,              // data
	    vbo_size);             // size
	VK_CHK_WITH_RET(ret, "render_buffer_write", false);


	// Don't create index buffer if size is zero.
	if (ibo_size == 0) {
		return true;
	}

	ret = render_buffer_init(  //
	    vk,                    // vk_bundle
	    ibo,                   // buffer
	    ibo_usage_flags,       // usage_flags
	    memory_property_flags, // memory_property_flags
	    ibo_size);             // size
	VK_CHK_WITH_RET(ret, "render_buffer_init", false);
	VK_NAME_BUFFER(vk, ibo->buffer, "mesh ibo");

	ret = render_buffer_write( //
	    vk,                    // vk_bundle
	    ibo,                   // buffer
	    indices,               // data
	    ibo_size);             // size
	VK_CHK_WITH_RET(ret, "render_buffer_write", false);

	return true;
}

XRT_CHECK_RESULT static bool
init_mesh_ubo_buffers(struct vk_bundle *vk, struct render_buffer ubo[XRT_MAX_VIEWS], uint32_t view_count)
{
	VkResult ret;

	// Using the same flags for all ubos.
	VkBufferUsageFlags ubo_usage_flags = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
	VkMemoryPropertyFlags memory_property_flags =
	    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;

	// Distortion ubo size.
	VkDeviceSize ubo_size = sizeof(struct render_gfx_mesh_ubo_data);
	for (uint32_t i = 0; i < view_count; ++i) {
		ret = render_buffer_init(vk,                    //
		                         &ubo[i],               //
		                         ubo_usage_flags,       //
		                         memory_property_flags, //
		                         ubo_size);             // size
		VK_CHK_WITH_RET(ret, "render_buffer_init", false);
		char name[20];
		snprintf(name, sizeof(name), "mesh ubo %d", i);
		VK_NAME_BUFFER(vk, ubo[i].buffer, name);

		ret = render_buffer_map(vk, &ubo[i]);
		VK_CHK_WITH_RET(ret, "render_buffer_map", false);
	}
	return true;
}


/*
 *
 * Compute
 *
 */

XRT_CHECK_RESULT static VkResult
create_compute_layer_descriptor_set_layout(struct vk_bundle *vk,
                                           uint32_t src_binding,
                                           uint32_t target_binding,
                                           uint32_t ubo_binding,
                                           uint32_t foveation_binding,
                                           uint32_t source_images_count,
                                           VkDescriptorSetLayout *out_descriptor_set_layout)
{
	VkResult ret;

	VkDescriptorSetLayoutBinding set_layout_bindings[4] = {
	    {
	        .binding = src_binding,
	        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	        .descriptorCount = source_images_count,
	        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
	    },
	    {
	        .binding = target_binding,
	        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
	        .descriptorCount = 1,
	        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
	    },
	    {
	        .binding = ubo_binding,
	        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
	        .descriptorCount = 1,
	        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
	    },
	    {
	        .binding = foveation_binding,
	        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
	        .descriptorCount = 1,
	        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
	    },
	};

	VkDescriptorSetLayoutCreateInfo set_layout_info = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
	    .bindingCount = ARRAY_SIZE(set_layout_bindings),
	    .pBindings = set_layout_bindings,
	};

	VkDescriptorSetLayout descriptor_set_layout = VK_NULL_HANDLE;
	ret = vk->vkCreateDescriptorSetLayout( //
	    vk->device,                        //
	    &set_layout_info,                  //
	    NULL,                              //
	    &descriptor_set_layout);           //
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout");

	*out_descriptor_set_layout = descriptor_set_layout;

	return VK_SUCCESS;
}

XRT_CHECK_RESULT static VkResult
create_compute_distortion_descriptor_set_layout(struct vk_bundle *vk,
                                                uint32_t src_binding,
                                                uint32_t distortion_binding,
                                                uint32_t target_binding,
                                                uint32_t ubo_binding,
                                                uint32_t view_count,
                                                VkDescriptorSetLayout *out_descriptor_set_layout)
{
	VkResult ret;

	VkDescriptorSetLayoutBinding set_layout_bindings[4] = {
	    {
	        .binding = src_binding,
	        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	        // Color views followed by the same number of depth views. Non-depth
	        // paths bind their color views again in the depth slots so every
	        // descriptor is valid without requiring partially-bound descriptor
	        // features.
	        .descriptorCount = 2 * view_count,
	        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
	    },
	    {
	        .binding = distortion_binding,
	        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	        .descriptorCount = 3 * view_count,
	        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
	    },
	    {
	        .binding = target_binding,
	        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
	        .descriptorCount = 1,
	        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
	    },
	    {
	        .binding = ubo_binding,
	        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
	        .descriptorCount = 1,
	        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
	    },
	};

	VkDescriptorSetLayoutCreateInfo set_layout_info = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
	    .bindingCount = ARRAY_SIZE(set_layout_bindings),
	    .pBindings = set_layout_bindings,
	};

	VkDescriptorSetLayout descriptor_set_layout = VK_NULL_HANDLE;
	ret = vk->vkCreateDescriptorSetLayout( //
	    vk->device,                        //
	    &set_layout_info,                  //
	    NULL,                              //
	    &descriptor_set_layout);           //
	VK_CHK_AND_RET(ret, "vkCreateDescriptorSetLayout");

	*out_descriptor_set_layout = descriptor_set_layout;

	return VK_SUCCESS;
}

/*
 *
 * Mock image.
 *
 */

XRT_CHECK_RESULT static VkResult
prepare_mock_image_locked(struct vk_bundle *vk, VkCommandBuffer cmd, VkImage dst)
{
	VkImageSubresourceRange subresource_range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .baseMipLevel = 0,
	    .levelCount = VK_REMAINING_MIP_LEVELS,
	    .baseArrayLayer = 0,
	    .layerCount = VK_REMAINING_ARRAY_LAYERS,
	};

	vk_cmd_image_barrier_gpu_locked(              //
	    vk,                                       //
	    cmd,                                      //
	    dst,                                      //
	    0,                                        //
	    VK_ACCESS_TRANSFER_WRITE_BIT,             //
	    VK_IMAGE_LAYOUT_UNDEFINED,                //
	    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, //
	    subresource_range);                       //

	return VK_SUCCESS;
}


/*
 *
 * Scratch image.
 *
 */

XRT_CHECK_RESULT static bool
create_scratch_image_and_view(struct vk_bundle *vk, VkExtent2D extent, struct render_scratch_color_image *rsci)
{
	VkResult ret;

	VkFormat srgb_format = VK_FORMAT_R8G8B8A8_SRGB;
	VkFormat unorm_format = VK_FORMAT_R8G8B8A8_UNORM;
	VkImageViewType view_type = VK_IMAGE_VIEW_TYPE_2D;

	VkDeviceMemory device_memory = VK_NULL_HANDLE;
	VkImage image = VK_NULL_HANDLE;
	VkImageView srgb_view = VK_NULL_HANDLE;
	VkImageView unorm_view = VK_NULL_HANDLE;

	// Both usages are common.
	VkImageUsageFlags unorm_usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

	// Very few cards support SRGB storage.
	VkImageUsageFlags srgb_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

	// Combination of both.
	VkImageUsageFlags image_usage = unorm_usage | srgb_usage;

	ret = vk_create_image_mutable_rgba( //
	    vk,                             // vk_bundle
	    extent,                         // extent
	    image_usage,                    // usage
	    &device_memory,                 // out_device_memory
	    &image);                        // out_image
	VK_CHK_WITH_RET(ret, "vk_create_image_mutable_rgba", false);

	VK_NAME_DEVICE_MEMORY(vk, device_memory, "render_scratch_color_image device_memory");
	VK_NAME_IMAGE(vk, image, "render_scratch_color_image image");

	VkImageSubresourceRange subresource_range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .baseMipLevel = 0,
	    .levelCount = VK_REMAINING_MIP_LEVELS,
	    .baseArrayLayer = 0,
	    .layerCount = VK_REMAINING_ARRAY_LAYERS,
	};

	ret = vk_create_view_usage( //
	    vk,                     // vk_bundle
	    image,                  // image
	    view_type,              // type
	    srgb_format,            // format
	    srgb_usage,             // image_usage
	    subresource_range,      // subresource_range
	    &srgb_view);            // out_image_view
	VK_CHK_WITH_RET(ret, "vk_create_view_usage", false);

	VK_NAME_IMAGE_VIEW(vk, srgb_view, "render_scratch_color_image image view srgb");

	ret = vk_create_view_usage( //
	    vk,                     // vk_bundle
	    image,                  // image
	    view_type,              // type
	    unorm_format,           // format
	    unorm_usage,            // image_usage
	    subresource_range,      // subresource_range
	    &unorm_view);           // out_image_view
	VK_CHK_WITH_RET(ret, "vk_create_view_usage", false);

	VK_NAME_IMAGE_VIEW(vk, unorm_view, "render_scratch_color_image image view unorm");

	rsci->device_memory = device_memory;
	rsci->image = image;
	rsci->srgb_view = srgb_view;
	rsci->unorm_view = unorm_view;

	return true;
}

static void
teardown_scratch_color_image(struct vk_bundle *vk, struct render_scratch_color_image *rsci)
{
	D(ImageView, rsci->unorm_view);
	D(ImageView, rsci->srgb_view);
	D(Image, rsci->image);
	DF(Memory, rsci->device_memory);
}


/*
 *
 * 'Exported' renderer functions.
 *
 */

#ifdef XRT_OS_OSX
static void
macos_pipeline_cache_build_path(struct vk_bundle *vk, char *out_path, size_t out_size)
{
	out_path[0] = '\0';

	const char *home = getenv("HOME");
	if (home == NULL || home[0] == '\0') {
		return;
	}

	char dir_path[512];
	int n = snprintf(dir_path, sizeof(dir_path), "%s/Library/Caches/monado", home);
	if (n <= 0 || (size_t)n >= sizeof(dir_path)) {
		return;
	}

	// Ensure ~/Library/Caches and ~/Library/Caches/monado exist.
	char parent_path[512];
	int pn = snprintf(parent_path, sizeof(parent_path), "%s/Library/Caches", home);
	if (pn > 0 && (size_t)pn < sizeof(parent_path)) {
		(void)mkdir(parent_path, 0700);
	}
	(void)mkdir(dir_path, 0700);

	VkPhysicalDeviceProperties pdp = {0};
	vk->vkGetPhysicalDeviceProperties(vk->physical_device, &pdp);

	int fn = snprintf(out_path, out_size, "%s/vk_pipeline_cache_%04x_%04x_%08x.bin", dir_path, pdp.vendorID,
	                  pdp.deviceID, pdp.driverVersion);
	if (fn <= 0 || (size_t)fn >= out_size) {
		out_path[0] = '\0';
	}
}

static VkResult
macos_pipeline_cache_create(struct render_resources *r)
{
	struct vk_bundle *vk = r->vk;
	r->pipeline_cache_disk.saved_size = 0;
	macos_pipeline_cache_build_path(vk, r->pipeline_cache_disk.path, sizeof(r->pipeline_cache_disk.path));

	void *initial_data = NULL;
	size_t initial_size = 0;

	if (r->pipeline_cache_disk.path[0] != '\0') {
		FILE *f = fopen(r->pipeline_cache_disk.path, "rb");
		if (f != NULL) {
			struct stat st;
			const size_t max_cache_bytes = 16u * 1024u * 1024u;
			if (fstat(fileno(f), &st) == 0 && st.st_size > 0 && (size_t)st.st_size <= max_cache_bytes) {
				initial_data = malloc((size_t)st.st_size);
				if (initial_data != NULL) {
					size_t nread = fread(initial_data, 1, (size_t)st.st_size, f);
					if (nread == (size_t)st.st_size) {
						initial_size = nread;
					} else {
						free(initial_data);
						initial_data = NULL;
					}
				}
			}
			fclose(f);
		}
	}

	VkPipelineCacheCreateInfo info = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
	    .initialDataSize = initial_size,
	    .pInitialData = initial_data,
	};

	VkResult ret = vk->vkCreatePipelineCache(vk->device, &info, NULL, &r->pipeline_cache);
	free(initial_data);
	if (ret == VK_SUCCESS) {
		r->pipeline_cache_disk.saved_size = initial_size;
		return VK_SUCCESS;
	}

	// Corrupt or incompatible cache blob: fall back cleanly to an empty cache.
	return vk_create_pipeline_cache(vk, &r->pipeline_cache);
}
#endif

void
render_resources_save_pipeline_cache(struct render_resources *r)
{
#ifdef XRT_OS_OSX
	if (r == NULL || r->vk == NULL || r->pipeline_cache == VK_NULL_HANDLE ||
	    r->pipeline_cache_disk.path[0] == '\0') {
		return;
	}

	struct vk_bundle *vk = r->vk;
	PFN_vkGetPipelineCacheData get_data =
	    (PFN_vkGetPipelineCacheData)vk->vkGetDeviceProcAddr(vk->device, "vkGetPipelineCacheData");
	if (get_data == NULL) {
		return;
	}

	size_t data_size = 0;
	if (get_data(vk->device, r->pipeline_cache, &data_size, NULL) != VK_SUCCESS) {
		return;
	}
	// Skip writing empty driver headers (e.g. <= 64 bytes) or unchanged caches.
	const size_t max_cache_bytes = 16u * 1024u * 1024u;
	if (data_size <= 64 || data_size <= r->pipeline_cache_disk.saved_size || data_size > max_cache_bytes) {
		return;
	}

	void *data = malloc(data_size);
	if (data == NULL) {
		return;
	}
	if (get_data(vk->device, r->pipeline_cache, &data_size, data) != VK_SUCCESS || data_size <= 64) {
		free(data);
		return;
	}

	char tmp_path[560];
	int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", r->pipeline_cache_disk.path, (long)getpid());
	if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
		free(data);
		return;
	}

	FILE *f = fopen(tmp_path, "wb");
	if (f == NULL) {
		free(data);
		return;
	}
	bool ok = fwrite(data, 1, data_size, f) == data_size;
	if (fclose(f) != 0) {
		ok = false;
	}
	free(data);

	if (ok && rename(tmp_path, r->pipeline_cache_disk.path) == 0) {
		r->pipeline_cache_disk.saved_size = data_size;
	} else {
		(void)unlink(tmp_path);
	}
#else
	(void)r;
#endif
}

bool
render_resources_ensure_compute(struct render_resources *r)
{
	if (r->compute.initialized) {
		return true;
	}

	struct vk_bundle *vk = r->vk;
	VkResult ret;
	xrt_result_t xret;

	VkBufferUsageFlags ubo_usage_flags = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
	VkMemoryPropertyFlags memory_property_flags =
	    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;

	const uint32_t compute_descriptor_count = //
	    1 +                                   // Shared/distortion run(s).
	    RENDER_MAX_LAYER_RUNS_COUNT(r);       // Layer shader run(s).

	struct vk_descriptor_pool_info compute_pool_info = {
	    // Layer sets use a second UBO for foveation maps.
	    .uniform_per_descriptor_count = 2,
	    // layer images
	    .sampler_per_descriptor_count = r->compute.layer.image_array_size + RENDER_DISTORTION_IMAGES_COUNT(r),
	    .storage_image_per_descriptor_count = 1,
	    .storage_buffer_per_descriptor_count = 0,
	    .descriptor_count = compute_descriptor_count,
	    .freeable = false,
	};

	ret = vk_create_descriptor_pool(  //
	    vk,                           // vk_bundle
	    &compute_pool_info,           // info
	    &r->compute.descriptor_pool); // out_descriptor_pool
	VK_CHK_WITH_RET(ret, "vk_create_descriptor_pool", false);

	VK_NAME_DESCRIPTOR_POOL(vk, r->compute.descriptor_pool, "render_resources compute descriptor pool");

	/*
	 * Layer pipeline
	 */

	ret = create_compute_layer_descriptor_set_layout( //
	    vk,                                           // vk_bundle
	    r->compute.src_binding,                       // src_binding,
	    r->compute.target_binding,                    // target_binding,
	    r->compute.ubo_binding,                       // ubo_binding,
	    r->compute.layer_foveation_binding,           // foveation_binding,
	    r->compute.layer.image_array_size,            // source_images_count,
	    &r->compute.layer.descriptor_set_layout);     // out_descriptor_set_layout
	VK_CHK_WITH_RET(ret, "create_compute_layer_descriptor_set_layout", false);

	VK_NAME_DESCRIPTOR_SET_LAYOUT(vk, r->compute.layer.descriptor_set_layout,
	                              "render_resources compute layer descriptor set layout");

	ret = vk_create_pipeline_layout(            //
	    vk,                                     // vk_bundle
	    r->compute.layer.descriptor_set_layout, // descriptor_set_layout
	    &r->compute.layer.pipeline_layout);     // out_pipeline_layout
	VK_CHK_WITH_RET(ret, "vk_create_pipeline_layout", false);

	VK_NAME_PIPELINE_LAYOUT(vk, r->compute.layer.pipeline_layout, "render_resources compute layer pipeline layout");

	xret = render_layer_pipeline_cache_create("render_resources compute layer", &r->compute.layer.pipeline_cache);
	XVK_CHK_WITH_RET(xret, "render_layer_pipeline_cache_create", false);

	xret = render_layer_pipeline_cache_init( //
	    r->compute.layer.pipeline_cache,     //
	    r->shaders->layer_comp,              //
	    r->compute.layer.pipeline_layout,    //
	    r->pipeline_cache);                  //
	XVK_CHK_WITH_RET(xret, "render_layer_pipeline_cache_init", false);

	struct render_layer_spec layer_variants[] = {
	    render_make_layer_spec(VK_FALSE, VK_TRUE, r->compute.layer.image_array_size,
	                           RENDER_LAYER_DEFAULT_INSET_BLEND_EDGE),
	    render_make_layer_spec(VK_TRUE, VK_TRUE, r->compute.layer.image_array_size,
	                           RENDER_LAYER_DEFAULT_INSET_BLEND_EDGE),
	};

#ifdef XRT_OS_OSX
	r->compute.layer.quad_bounds_enabled = debug_get_bool_option_macos_quad_bounds();
	r->compute.layer.common_layers_enabled = debug_get_bool_option_macos_common_layers();
	r->compute.layer.common_layers_logged = false;
	if (r->compute.layer.common_layers_enabled)
		VK_INFO(r->vk, "Compute common-layer specialization enabled");
	if (r->compute.layer.quad_bounds_enabled)
		VK_INFO(r->vk, "Compute quad bounds rejection enabled");
#else
	r->compute.layer.quad_bounds_enabled = false;
	r->compute.layer.common_layers_enabled = false;
#endif
	for (uint32_t i = 0; i < ARRAY_SIZE(layer_variants); ++i) {
		layer_variants[i].use_quad_bounds = r->compute.layer.quad_bounds_enabled;
	}

	xret = render_layer_pipeline_cache_prewarm( //
	    r->compute.layer.pipeline_cache,        //
	    vk,                                     //
	    layer_variants,                         //
	    ARRAY_SIZE(layer_variants));            //
	XVK_CHK_WITH_RET(xret, "render_layer_pipeline_cache_prewarm", false);

	xret = render_layer_pipeline_cache_get(       //
	    r->compute.layer.pipeline_cache,          //
	    vk,                                       //
	    &layer_variants[0],                       //
	    &r->compute.layer.non_timewarp_pipeline); //
	XVK_CHK_WITH_RET(xret, "render_layer_pipeline_cache_get", false);

	VK_NAME_PIPELINE(vk, r->compute.layer.non_timewarp_pipeline,
	                 "render_resources compute layer non timewarp pipeline");

	xret = render_layer_pipeline_cache_get(   //
	    r->compute.layer.pipeline_cache,      //
	    vk,                                   //
	    &layer_variants[1],                   //
	    &r->compute.layer.timewarp_pipeline); //
	XVK_CHK_WITH_RET(xret, "render_layer_pipeline_cache_get", false);

	VK_NAME_PIPELINE(vk, r->compute.layer.timewarp_pipeline, "render_resources compute layer timewarp pipeline");

	if (r->compute.layer.common_layers_enabled) {
		for (uint32_t i = 0; i < ARRAY_SIZE(layer_variants); ++i) {
			layer_variants[i].use_common_layers = VK_TRUE;
		}
		xret = render_layer_pipeline_cache_prewarm(r->compute.layer.pipeline_cache, vk, layer_variants,
		                                           ARRAY_SIZE(layer_variants));
		XVK_CHK_WITH_RET(xret, "render_layer_pipeline_cache_prewarm common", false);
		xret = render_layer_pipeline_cache_get(r->compute.layer.pipeline_cache, vk, &layer_variants[0],
		                                       &r->compute.layer.common_non_timewarp_pipeline);
		XVK_CHK_WITH_RET(xret, "render_layer_pipeline_cache_get common non-timewarp", false);
		xret = render_layer_pipeline_cache_get(r->compute.layer.pipeline_cache, vk, &layer_variants[1],
		                                       &r->compute.layer.common_timewarp_pipeline);
		XVK_CHK_WITH_RET(xret, "render_layer_pipeline_cache_get common timewarp", false);
	}

	// 64 KiB is the guaranteed-safe maxUniformBufferRange on common drivers,
	// including MoltenVK; the per-layer depth data leaves little headroom.
	static_assert(sizeof(struct render_compute_layer_ubo_data) <= 65536,
	              "Layer UBO exceeds the 64 KiB uniform buffer range");
	size_t layer_ubo_size = sizeof(struct render_compute_layer_ubo_data);

	for (uint32_t i = 0; i < r->view_count; i++) {
		ret = render_buffer_init(      //
		    vk,                        // vk_bundle
		    &r->compute.layer.ubos[i], // buffer
		    ubo_usage_flags,           // usage_flags
		    memory_property_flags,     // memory_property_flags
		    layer_ubo_size);           // size
		VK_CHK_WITH_RET(ret, "render_buffer_init", false);
		VK_NAME_BUFFER(vk, r->compute.layer.ubos[i].buffer, "render_resources compute layer ubo");

		ret = render_buffer_map(        //
		    vk,                         // vk_bundle
		    &r->compute.layer.ubos[i]); // buffer
		VK_CHK_WITH_RET(ret, "render_buffer_map", false);

		ret = render_buffer_init(                                    //
		    vk,                                                      // vk_bundle
		    &r->compute.layer.foveation_ubos[i],                     // buffer
		    ubo_usage_flags,                                         // usage_flags
		    memory_property_flags,                                   // memory_property_flags
		    sizeof(struct render_compute_layer_foveation_ubo_data)); // size
		VK_CHK_WITH_RET(ret, "render_buffer_init", false);
		VK_NAME_BUFFER(vk, r->compute.layer.foveation_ubos[i].buffer,
		               "render_resources compute layer foveation ubo");

		ret = render_buffer_map(                  //
		    vk,                                   // vk_bundle
		    &r->compute.layer.foveation_ubos[i]); // buffer
		VK_CHK_WITH_RET(ret, "render_buffer_map", false);
		U_ZERO((struct render_compute_layer_foveation_ubo_data *)r->compute.layer.foveation_ubos[i].mapped);
	}


	/*
	 * Distortion pipeline
	 */

	ret = create_compute_distortion_descriptor_set_layout( //
	    vk,                                                // vk_bundle
	    r->compute.src_binding,                            // src_binding,
	    r->compute.distortion_binding,                     // distortion_binding,
	    r->compute.target_binding,                         // target_binding,
	    r->compute.ubo_binding,                            // ubo_binding,
	    r->view_count,                                     // view_count
	    &r->compute.distortion.descriptor_set_layout);     // out_descriptor_set_layout
	VK_CHK_WITH_RET(ret, "create_compute_distortion_descriptor_set_layout", false);

	VK_NAME_DESCRIPTOR_SET_LAYOUT(vk, r->compute.distortion.descriptor_set_layout,
	                              "render_resources compute distortion descriptor set layout");

	ret = vk_create_pipeline_layout(                 //
	    vk,                                          // vk_bundle
	    r->compute.distortion.descriptor_set_layout, // descriptor_set_layout
	    &r->compute.distortion.pipeline_layout);     // out_pipeline_layout
	VK_CHK_WITH_RET(ret, "vk_create_pipeline_layout", false);

	VK_NAME_PIPELINE_LAYOUT(vk, r->compute.distortion.pipeline_layout,
	                        "render_resources compute distortion pipeline layout");

	xret = render_distortion_pipeline_cache_create("render_resources compute distortion",
	                                               &r->compute.distortion.pipeline_cache);
	XVK_CHK_WITH_RET(xret, "render_distortion_pipeline_cache_create", false);

	xret = render_distortion_pipeline_cache_init( //
	    r->compute.distortion.pipeline_cache,     //
	    r->shaders->distortion_comp,              //
	    r->compute.distortion.pipeline_layout,    //
	    r->pipeline_cache);                       //
	XVK_CHK_WITH_RET(xret, "render_distortion_pipeline_cache_init", false);

	struct render_distortion_spec distortion_variants[] = {
	    render_make_distortion_spec(RENDER_DISTORTION_IMAGE_DIMENSIONS, VK_FALSE, r->view_count),
	    render_make_distortion_spec(RENDER_DISTORTION_IMAGE_DIMENSIONS, VK_TRUE, r->view_count),
	};
	for (size_t i = 0; i < ARRAY_SIZE(distortion_variants); i++) {
		distortion_variants[i].use_identity_distortion = r->compute.use_identity_distortion;
		distortion_variants[i].source_filter = (uint32_t)r->source_filter;
	}

	xret = render_distortion_pipeline_cache_prewarm( //
	    r->compute.distortion.pipeline_cache,        //
	    vk,                                          //
	    distortion_variants,                         //
	    ARRAY_SIZE(distortion_variants));            //
	XVK_CHK_WITH_RET(xret, "render_distortion_pipeline_cache_prewarm", false);

	xret = render_distortion_pipeline_cache_get( //
	    r->compute.distortion.pipeline_cache,    //
	    vk,                                      //
	    &distortion_variants[0],                 //
	    &r->compute.distortion.pipeline);        //
	XVK_CHK_WITH_RET(xret, "render_distortion_pipeline_cache_get", false);

	VK_NAME_PIPELINE(vk, r->compute.distortion.pipeline, "render_resources compute distortion pipeline");

	xret = render_distortion_pipeline_cache_get(   //
	    r->compute.distortion.pipeline_cache,      //
	    vk,                                        //
	    &distortion_variants[1],                   //
	    &r->compute.distortion.timewarp_pipeline); //
	XVK_CHK_WITH_RET(xret, "render_distortion_pipeline_cache_get", false);

	VK_NAME_PIPELINE(vk, r->compute.distortion.timewarp_pipeline,
	                 "render_resources compute distortion timewarp pipeline");

	size_t distortion_ubo_size = sizeof(struct render_compute_distortion_ubo_data);

	ret = render_buffer_init(       //
	    vk,                         // vk_bundle
	    &r->compute.distortion.ubo, // buffer
	    ubo_usage_flags,            // usage_flags
	    memory_property_flags,      // memory_property_flags
	    distortion_ubo_size);       // size
	VK_CHK_WITH_RET(ret, "render_buffer_init", false);
	VK_NAME_BUFFER(vk, r->compute.distortion.ubo.buffer, "render_resources compute distortion ubo");
	ret = render_buffer_map(         //
	    vk,                          // vk_bundle
	    &r->compute.distortion.ubo); // buffer
	VK_CHK_WITH_RET(ret, "render_buffer_map", false);


	/*
	 * Clear pipeline.
	 */

	ret = vk_create_compute_pipeline(          //
	    vk,                                    // vk_bundle
	    r->pipeline_cache,                     // pipeline_cache
	    r->shaders->clear_comp,                // shader
	    r->compute.distortion.pipeline_layout, // pipeline_layout
	    NULL,                                  // specialization_info
	    &r->compute.clear.pipeline);           // out_compute_pipeline
	VK_CHK_WITH_RET(ret, "vk_create_compute_pipeline", false);

	VK_NAME_PIPELINE(vk, r->compute.clear.pipeline, "render_resources compute clear pipeline");

	size_t clear_ubo_size = sizeof(struct render_compute_distortion_ubo_data);

	ret = render_buffer_init(  //
	    vk,                    // vk_bundle
	    &r->compute.clear.ubo, // buffer
	    ubo_usage_flags,       // usage_flags
	    memory_property_flags, // memory_property_flags
	    clear_ubo_size);       // size
	VK_CHK_WITH_RET(ret, "render_buffer_init", false);
	VK_NAME_BUFFER(vk, r->compute.clear.ubo.buffer, "render_resources compute clear ubo");

	ret = render_buffer_map(    //
	    vk,                     // vk_bundle
	    &r->compute.clear.ubo); // buffer
	VK_CHK_WITH_RET(ret, "render_buffer_map", false);

	r->compute.initialized = true;
	render_resources_save_pipeline_cache(r);
	return true;
}

bool
render_resources_init(struct render_resources *r,
                      struct render_shaders *shaders,
                      struct vk_bundle *vk,
                      struct xrt_device *xdev)
{
	VkResult ret;
	bool bret;

	/*
	 * Main pointers.
	 */

	r->vk = vk;
	r->shaders = shaders;

	const char *source_filter = debug_get_option_source_filter();
	r->source_filter = RENDER_SOURCE_FILTER_BILINEAR;
	if (source_filter != NULL && strcmp(source_filter, "catmull-rom") == 0) {
		r->source_filter = RENDER_SOURCE_FILTER_CATMULL_ROM;
		U_LOG_I("Distortion source filter: Catmull-Rom");
	} else if (source_filter != NULL && strcmp(source_filter, "catmull-rom-green") == 0) {
		r->source_filter = RENDER_SOURCE_FILTER_CATMULL_ROM_GREEN;
		U_LOG_I("Distortion source filter: Catmull-Rom for green");
	} else if (source_filter != NULL && strcmp(source_filter, "bilinear") != 0) {
		U_LOG_W("Unknown XRT_COMPOSITOR_SOURCE_FILTER '%s', using bilinear", source_filter);
	}


	/*
	 * Constants
	 */

	r->view_count = xdev->hmd->view_count;
	r->mesh.src_binding = 0;
	r->mesh.ubo_binding = 1;
	r->mesh.foveation_binding = 2;
	struct xrt_hmd_parts *parts = xdev->hmd;
	for (uint32_t i = 0; i < r->view_count; ++i) {
		render_calc_uv_to_tangent_lengths_rect(&parts->distortion.fov[i], &r->distortion.uv_to_tanangle[i]);
	}
	r->mesh.vertex_count = parts->distortion.mesh.vertex_count;
	r->mesh.stride = parts->distortion.mesh.stride;
	r->mesh.index_count_total = parts->distortion.mesh.index_count_total;
	for (uint32_t i = 0; i < r->view_count; ++i) {
		r->mesh.index_counts[i] = parts->distortion.mesh.index_counts[i];
		r->mesh.index_offsets[i] = parts->distortion.mesh.index_offsets[i];
	}
	r->compute.src_binding = 0;
	r->compute.distortion_binding = 1;
	r->compute.target_binding = 2;
	r->compute.ubo_binding = 3;
	r->compute.layer_foveation_binding = 4;

	r->compute.layer.image_array_size =
	    MIN(vk->limits.max_per_stage_descriptor_sampled_images, RENDER_MAX_IMAGES_SIZE);
	r->compute.initialized = false;
	// For NONE-distortion devices, bypass sampled distortion textures entirely.
	r->compute.use_identity_distortion = (xdev->hmd->distortion.models & XRT_DISTORTION_MODEL_NONE) != 0 &&
	                                     (xdev->hmd->distortion.models & XRT_DISTORTION_MODEL_COMPUTE) == 0 &&
	                                     xdev->compute_distortion == NULL;


	/*
	 * Common samplers.
	 */

	ret = vk_create_sampler(                   //
	    vk,                                    // vk_bundle
	    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, // clamp_mode
	    &r->samplers.mock);                    // out_sampler
	VK_CHK_WITH_RET(ret, "vk_create_sampler", false);

	VK_NAME_SAMPLER(vk, r->samplers.mock, "render_resources sampler mock");

	ret = vk_create_sampler(            //
	    vk,                             // vk_bundle
	    VK_SAMPLER_ADDRESS_MODE_REPEAT, // clamp_mode
	    &r->samplers.repeat);           // out_sampler
	VK_CHK_WITH_RET(ret, "vk_create_sampler", false);

	VK_NAME_SAMPLER(vk, r->samplers.repeat, "render_resources sampler repeat");

	ret = vk_create_sampler(                   //
	    vk,                                    // vk_bundle
	    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, // clamp_mode
	    &r->samplers.clamp_to_edge);           // out_sampler
	VK_CHK_WITH_RET(ret, "vk_create_sampler", false);

	VK_NAME_SAMPLER(vk, r->samplers.clamp_to_edge, "render_resources sampler clamp_to_edge");

	ret = vk_create_sampler_with_filter(       //
	    vk,                                    // vk_bundle
	    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, // clamp_mode
	    VK_FILTER_NEAREST,                     // filter
	    &r->samplers.nearest_clamp_to_edge);   // out_sampler
	VK_CHK_WITH_RET(ret, "vk_create_sampler_with_filter", false);

	VK_NAME_SAMPLER(vk, r->samplers.nearest_clamp_to_edge, "render_resources sampler nearest_clamp_to_edge");

	ret = vk_create_sampler(                     //
	    vk,                                      // vk_bundle
	    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, // clamp_mode
	    &r->samplers.clamp_to_border_black);     // out_sampler
	VK_CHK_WITH_RET(ret, "vk_create_sampler", false);

	VK_NAME_SAMPLER(vk, r->samplers.clamp_to_border_black, "render_resources sampler clamp_to_border_black");


	/*
	 * Command buffer pool, needs to go first.
	 */

	ret = vk_cmd_pool_init(vk, &r->distortion_pool, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT);
	VK_CHK_WITH_RET(ret, "vk_cmd_pool_init", false);

	VK_NAME_COMMAND_POOL(vk, r->distortion_pool.pool, "render_resources distortion command pool");

	VkCommandPoolCreateInfo command_pool_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	    .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
	    .queueFamilyIndex = vk->main_queue->family_index,
	};

	ret = vk->vkCreateCommandPool(vk->device, &command_pool_info, NULL, &r->cmd_pool);
	VK_CHK_WITH_RET(ret, "vkCreateCommandPool", false);

	VK_NAME_COMMAND_POOL(vk, r->cmd_pool, "render_resources command pool");

#ifdef XRT_OS_OSX
	if (debug_get_bool_option_log_apple_samples()) {
		for (uint32_t i = 0; i < r->view_count; ++i) {
			ret = render_buffer_init(                                                          //
			    vk,                                                                            //
			    &r->apple_source_debug.buffers[i],                                             //
			    VK_BUFFER_USAGE_TRANSFER_DST_BIT,                                              //
			    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |                                          //
			        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, //
			    8);                                                                            //
			VK_CHK_WITH_RET(ret, "render_buffer_init", false);

			ret = render_buffer_map(vk, &r->apple_source_debug.buffers[i]);
			VK_CHK_WITH_RET(ret, "render_buffer_map", false);
		}

		ret = render_buffer_init(                                                          //
		    vk,                                                                            //
		    &r->apple_target_debug.buffer,                                                 //
		    VK_BUFFER_USAGE_TRANSFER_DST_BIT,                                              //
		    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |                                          //
		        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, //
		    12);                                                                           //
		VK_CHK_WITH_RET(ret, "render_buffer_init", false);

		ret = render_buffer_map(vk, &r->apple_target_debug.buffer);
		VK_CHK_WITH_RET(ret, "render_buffer_map", false);
	}
#endif


	/*
	 * Mock, used as a default image empty image.
	 */

	{
		VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
		VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT;
		VkExtent2D extent = {1, 1};

		VkImageSubresourceRange subresource_range = {
		    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
		    .baseMipLevel = 0,
		    .levelCount = 1,
		    .baseArrayLayer = 0,
		    .layerCount = 1,
		};

		ret = vk_create_image_simple( //
		    vk,                       // vk_bundle
		    extent,                   // extent
		    format,                   // format
		    usage,                    // usage
		    &r->mock.color.memory,    // out_mem
		    &r->mock.color.image);    // out_image
		VK_CHK_WITH_RET(ret, "vk_create_image_simple", false);

		VK_NAME_DEVICE_MEMORY(vk, r->mock.color.memory, "render_resources mock color device memory");
		VK_NAME_IMAGE(vk, r->mock.color.image, "render_resources mock color image");

		ret = vk_create_view(           //
		    vk,                         // vk_bundle
		    r->mock.color.image,        // image
		    VK_IMAGE_VIEW_TYPE_2D,      // type
		    format,                     // format
		    subresource_range,          // subresource_range
		    &r->mock.color.image_view); // out_view
		VK_CHK_WITH_RET(ret, "vk_create_view", false);

		VK_NAME_IMAGE_VIEW(vk, r->mock.color.image_view, "render_resources mock color image view");


		VkCommandBuffer cmd = VK_NULL_HANDLE;
		ret = vk_cmd_create_and_begin_cmd_buffer_locked(vk, r->cmd_pool, 0, &cmd);
		VK_CHK_WITH_RET(ret, "vk_cmd_create_and_begin_cmd_buffer_locked", false);

		VK_NAME_COMMAND_BUFFER(vk, cmd, "render_resources mock command buffer");

		ret = prepare_mock_image_locked( //
		    vk,                          // vk_bundle
		    cmd,                         // cmd
		    r->mock.color.image);        // dst
		VK_CHK_WITH_RET(ret, "prepare_mock_image_locked", false);

		ret = vk_cmd_end_submit_wait_and_free_cmd_buffer_locked(vk, vk->main_queue, r->cmd_pool, cmd);
		VK_CHK_WITH_RET(ret, "vk_cmd_end_submit_wait_and_free_cmd_buffer_locked", false);

		// No need to wait, submit waits on the fence.
	}


	/*
	 * Shared
	 */

#ifdef XRT_OS_OSX
	ret = macos_pipeline_cache_create(r);
#else
	ret = vk_create_pipeline_cache(vk, &r->pipeline_cache);
#endif
	VK_CHK_WITH_RET(ret, "vk_create_pipeline_cache", false);

	VK_NAME_PIPELINE_CACHE(vk, r->pipeline_cache, "render_resources pipeline cache");

	VkCommandBufferAllocateInfo cmd_buffer_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = r->cmd_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = 1,
	};

	ret = vk->vkAllocateCommandBuffers( //
	    vk->device,                     // device
	    &cmd_buffer_info,               // pAllocateInfo
	    &r->cmd);                       // pCommandBuffers
	VK_CHK_WITH_RET(ret, "vkAllocateCommandBuffers", false);

	VK_NAME_COMMAND_BUFFER(vk, r->cmd, "render_resources command buffer");


	/*
	 * Gfx.
	 */

	{
		// Number of layer shader runs (views) times number of layers.
		const uint32_t layer_shader_count = RENDER_MAX_LAYER_RUNS_COUNT(r) * RENDER_MAX_LAYERS;

		// Two mesh distortion runs.
		const uint32_t mesh_shader_count = RENDER_MAX_LAYER_RUNS_COUNT(r);

		struct vk_descriptor_pool_info mesh_pool_info = {
		    // The draw's UBO and its source's foveation map; the mesh also
		    // samples a quad-view inset.
		    .uniform_per_descriptor_count = 2,
		    .sampler_per_descriptor_count = 2,
		    .storage_image_per_descriptor_count = 0,
		    .storage_buffer_per_descriptor_count = 0,
		    .descriptor_count = layer_shader_count + mesh_shader_count,
		    .freeable = false,
		};

		ret = vk_create_descriptor_pool(          //
		    vk,                                   // vk_bundle
		    &mesh_pool_info,                      // info
		    &r->gfx.ubo_and_src_descriptor_pool); // out_descriptor_pool
		VK_CHK_WITH_RET(ret, "vk_create_descriptor_pool", false);

		VK_NAME_DESCRIPTOR_POOL(vk, r->gfx.ubo_and_src_descriptor_pool,
		                        "render_resources ubo and src descriptor pool");

		VkBufferUsageFlags usage_flags = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
		VkMemoryPropertyFlags memory_property_flags = //
		    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |    //
		    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;      //

		uint32_t buffer_count = 0;

		// One UBO per layer shader.
		buffer_count += layer_shader_count;

		// One UBO per mesh shader.
		buffer_count += RENDER_MAX_LAYER_RUNS_COUNT(r);

		// We currently use the aligmnent as max UBO size.
		static_assert(sizeof(struct render_gfx_mesh_ubo_data) <= RENDER_ALWAYS_SAFE_UBO_ALIGNMENT, "MAX");

		// Calculate size.
		VkDeviceSize size = buffer_count * RENDER_ALWAYS_SAFE_UBO_ALIGNMENT;

		// Foveation maps for the foveated draws, larger than one slot each.
		const VkDeviceSize foveation_slot_size =
		    (sizeof(struct render_gfx_foveation_ubo_data) + RENDER_ALWAYS_SAFE_UBO_ALIGNMENT - 1) /
		    RENDER_ALWAYS_SAFE_UBO_ALIGNMENT * RENDER_ALWAYS_SAFE_UBO_ALIGNMENT;
		size += RENDER_MAX_LAYER_RUNS_COUNT(r) * RENDER_GFX_MAX_FOVEATED_DRAWS_PER_VIEW * foveation_slot_size;

		ret = render_buffer_init(  //
		    vk,                    // vk_bundle
		    &r->gfx.shared_ubo,    // buffer
		    usage_flags,           // usage_flags
		    memory_property_flags, // memory_property_flags
		    size);                 // size
		VK_CHK_WITH_RET(ret, "render_buffer_init", false);
		VK_NAME_BUFFER(vk, r->gfx.shared_ubo.buffer, "render_resources gfx shared ubo");

		ret = render_buffer_map( //
		    vk,                  // vk_bundle
		    &r->gfx.shared_ubo); // buffer
		VK_CHK_WITH_RET(ret, "render_buffer_map", false);

		// Bound for every draw whose source is not foveated.
		struct render_gfx_foveation_ubo_data foveation_disabled = XRT_STRUCT_INIT;
		ret = render_buffer_init(           //
		    vk,                             // vk_bundle
		    &r->gfx.foveation_disabled_ubo, // buffer
		    usage_flags,                    // usage_flags
		    memory_property_flags,          // memory_property_flags
		    sizeof(foveation_disabled));    // size
		VK_CHK_WITH_RET(ret, "render_buffer_init", false);

		ret = render_buffer_write(          //
		    vk,                             // vk_bundle
		    &r->gfx.foveation_disabled_ubo, // buffer
		    &foveation_disabled,            // data
		    sizeof(foveation_disabled));    // size
		VK_CHK_WITH_RET(ret, "render_buffer_write", false);
		VK_NAME_BUFFER(vk, r->gfx.foveation_disabled_ubo.buffer, "render_resources gfx foveation disabled ubo");
	}


	/*
	 * Gfx layer.
	 */

	ret = create_gfx_ubo_and_src_descriptor_set_layout( //
	    vk,                                             // vk_bundle
	    RENDER_BINDING_LAYER_SHARED_UBO,                // ubo_binding
	    RENDER_BINDING_LAYER_SHARED_SRC,                // src_binding
	    1,                                              // src_count
	    RENDER_BINDING_LAYER_PROJECTION_FOVEATION,      // foveation_binding
	    &r->gfx.layer.shared.descriptor_set_layout);    // out_descriptor_set_layout
	VK_CHK_WITH_RET(ret, "create_gfx_ubo_and_src_descriptor_set_layout", false);

	VK_NAME_DESCRIPTOR_SET_LAYOUT(vk, r->gfx.layer.shared.descriptor_set_layout,
	                              "render_resources gfx layer shared descriptor set layout");

	ret = vk_create_pipeline_layout(               //
	    vk,                                        // vk_bundle
	    r->gfx.layer.shared.descriptor_set_layout, // descriptor_set_layout
	    &r->gfx.layer.shared.pipeline_layout);     // out_pipeline_layout
	VK_CHK_WITH_RET(ret, "vk_create_pipeline_layout", false);

	VK_NAME_PIPELINE_LAYOUT(vk, r->gfx.layer.shared.pipeline_layout,
	                        "render_resources gfx layer shared pipeline layout");


	/*
	 * Mesh static.
	 */

	ret = create_gfx_ubo_and_src_descriptor_set_layout( //
	    vk,                                             // vk_bundle
	    r->mesh.ubo_binding,                            // ubo_binding
	    r->mesh.src_binding,                            // src_binding
	    2,                                              // src_count: source, quad-view inset
	    r->mesh.foveation_binding,                      // foveation_binding
	    &r->mesh.descriptor_set_layout);                // out_mesh_descriptor_set_layout
	VK_CHK_WITH_RET(ret, "create_gfx_ubo_and_src_descriptor_set_layout", false);

	VK_NAME_DESCRIPTOR_SET_LAYOUT(vk, r->mesh.descriptor_set_layout, "render_resources mesh descriptor set layout");

	ret = vk_create_pipeline_layout(   //
	    vk,                            // vk_bundle
	    r->mesh.descriptor_set_layout, // descriptor_set_layout
	    &r->mesh.pipeline_layout);     // out_pipeline_layout
	VK_CHK_WITH_RET(ret, "vk_create_pipeline_layout", false);

	VK_NAME_PIPELINE_LAYOUT(vk, r->mesh.pipeline_layout, "render_resources mesh pipeline layout");

	bret = init_mesh_vertex_buffers(     //
	    vk,                              //
	    &r->mesh.vbo,                    //
	    &r->mesh.ibo,                    //
	    r->mesh.vertex_count,            //
	    r->mesh.stride,                  //
	    parts->distortion.mesh.vertices, //
	    r->mesh.index_count_total,       //
	    parts->distortion.mesh.indices); //
	if (!bret) {
		return false;
	}

	bret = init_mesh_ubo_buffers(     //
	    vk,                           //
	    r->mesh.ubos, r->view_count); //
	if (!bret) {
		return false;
	}


	/*
	 * Compute static resources & pipelines are initialized lazily on first
	 * render_compute_init() (or eagerly via render_resources_ensure_compute()
	 * when the compositor runs in compute mode) so graphics-only sessions do
	 * not pay compute pipeline compilation or UBO allocation overhead.
	 */


	/*
	 * Compute distortion textures, not created until later.
	 */

	for (uint32_t i = 0; i < RENDER_DISTORTION_IMAGES_COUNT(r); i++) {
		r->distortion.image_views[i] = VK_NULL_HANDLE;
	}
	for (uint32_t i = 0; i < RENDER_DISTORTION_IMAGES_COUNT(r); i++) {
		r->distortion.images[i] = VK_NULL_HANDLE;
	}
	for (uint32_t i = 0; i < RENDER_DISTORTION_IMAGES_COUNT(r); i++) {
		r->distortion.device_memories[i] = VK_NULL_HANDLE;
	}


	/*
	 * Timestamp pool.
	 */

	r->gpu_pass_timing = false;
#ifdef XRT_OS_OSX
	r->gpu_pass_timing = debug_get_bool_option_macos_gpu_pass_timing();
#endif
	VkQueryPoolCreateInfo poolInfo = {
	    .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
	    .pNext = NULL,
	    .flags = 0, // Reserved.
	    .queryType = VK_QUERY_TYPE_TIMESTAMP,
	    .queryCount = r->gpu_pass_timing ? 9 : 2, // Frame and optional pass pairs.
	    .pipelineStatistics = 0,                  // Not used.
	};

	vk->vkCreateQueryPool( //
	    vk->device,        // device
	    &poolInfo,         // pCreateInfo
	    NULL,              // pAllocator
	    &r->query_pool);   // pQueryPool

	VK_NAME_QUERY_POOL(vk, r->query_pool, "render_resources query pool");

	/*
	 * Done
	 */

	U_LOG_I("New renderer initialized!");

	return true;
}

void
render_resources_fini(struct render_resources *r)
{
	// We were never initialised or already closed, always safe to call this function.
	if (r->vk == NULL) {
		return;
	}

	struct vk_bundle *vk = r->vk;

#ifdef XRT_OS_OSX
	for (uint32_t i = 0; i < r->view_count; ++i) {
		render_buffer_fini(vk, &r->apple_source_debug.buffers[i]);
	}

	render_buffer_fini(vk, &r->apple_target_debug.buffer);
#endif

	render_depth_mesh_fini(r);

	D(Sampler, r->samplers.mock);
	D(Sampler, r->samplers.repeat);
	D(Sampler, r->samplers.clamp_to_edge);
	D(Sampler, r->samplers.nearest_clamp_to_edge);
	D(Sampler, r->samplers.clamp_to_border_black);

	D(ImageView, r->mock.color.image_view);
	D(Image, r->mock.color.image);
	DF(Memory, r->mock.color.memory);

	render_buffer_fini(vk, &r->gfx.shared_ubo);
	render_buffer_fini(vk, &r->gfx.foveation_disabled_ubo);
	D(DescriptorPool, r->gfx.ubo_and_src_descriptor_pool);

	D(DescriptorSetLayout, r->gfx.layer.shared.descriptor_set_layout);
	D(PipelineLayout, r->gfx.layer.shared.pipeline_layout);

	D(DescriptorSetLayout, r->mesh.descriptor_set_layout);
	D(PipelineLayout, r->mesh.pipeline_layout);
	render_resources_save_pipeline_cache(r);
	D(PipelineCache, r->pipeline_cache);
	D(QueryPool, r->query_pool);
	render_buffer_fini(vk, &r->mesh.vbo);
	render_buffer_fini(vk, &r->mesh.ibo);
	for (uint32_t i = 0; i < r->view_count; ++i) {
		render_buffer_fini(vk, &r->mesh.ubos[i]);
	}

	D(DescriptorPool, r->compute.descriptor_pool);

	D(DescriptorSetLayout, r->compute.layer.descriptor_set_layout);
	if (r->compute.layer.pipeline_cache != NULL) {
		r->compute.layer.non_timewarp_pipeline = VK_NULL_HANDLE;
		r->compute.layer.timewarp_pipeline = VK_NULL_HANDLE;
		r->compute.layer.common_non_timewarp_pipeline = VK_NULL_HANDLE;
		r->compute.layer.common_timewarp_pipeline = VK_NULL_HANDLE;
		render_layer_pipeline_cache_destroy(&r->compute.layer.pipeline_cache, vk);
	}
	D(PipelineLayout, r->compute.layer.pipeline_layout);

	D(DescriptorSetLayout, r->compute.distortion.descriptor_set_layout);
	if (r->compute.distortion.pipeline_cache != NULL) {
		r->compute.distortion.pipeline = VK_NULL_HANDLE;
		r->compute.distortion.timewarp_pipeline = VK_NULL_HANDLE;
		render_distortion_pipeline_cache_destroy(&r->compute.distortion.pipeline_cache, vk);
	}
	D(PipelineLayout, r->compute.distortion.pipeline_layout);

	D(Pipeline, r->compute.clear.pipeline);

	render_distortion_images_fini(r);
	render_buffer_fini(vk, &r->compute.clear.ubo);
	for (uint32_t i = 0; i < r->view_count; i++) {
		render_buffer_fini(vk, &r->compute.layer.ubos[i]);
		render_buffer_fini(vk, &r->compute.layer.foveation_ubos[i]);
	}
	render_buffer_fini(vk, &r->compute.distortion.ubo);
	r->compute.initialized = false;

	vk_cmd_pool_destroy(vk, &r->distortion_pool);
	D(CommandPool, r->cmd_pool);

	// Finally forget about the vk bundle. We do not own it!
	r->vk = NULL;
}

bool
render_resources_get_timestamps(struct render_resources *r, uint64_t *out_gpu_start_ns, uint64_t *out_gpu_end_ns)
{
	struct vk_bundle *vk = r->vk;
	VkResult ret = VK_SUCCESS;

	// Simple pre-check, needed by vk_convert_device_timestamps_to_host_ns.
	if (!vk->has_EXT_calibrated_timestamps && !vk->has_KHR_calibrated_timestamps) {
		return false;
	}


	/*
	 * Query how long things took.
	 */

	/*
	 * Callers read these only after the frame's fence or a queue idle, so
	 * the results are already available. Do not wait: a driver that has
	 * not made them available (KosmicKrisp after a GPU stall) would turn
	 * a missing timing sample into VK_ERROR_DEVICE_LOST. Skip the sample.
	 */
	VkQueryResultFlags flags = VK_QUERY_RESULT_64_BIT;
	uint64_t timestamps[2] = {0};

	ret = vk->vkGetQueryPoolResults( //
	    vk->device,                  // device
	    r->query_pool,               // queryPool
	    0,                           // firstQuery
	    2,                           // queryCount
	    sizeof(uint64_t) * 2,        // dataSize
	    timestamps,                  // pData
	    sizeof(uint64_t),            // stride
	    flags);                      // flags

	if (ret != VK_SUCCESS) {
		return false;
	}


	/*
	 * Convert from GPU context to CPU context, has to be
	 * done fairly quickly after timestamps has been made.
	 */
	ret = vk_convert_device_timestamps_to_host_ns(vk, 2, timestamps);
	if (ret != VK_SUCCESS) {
		return false;
	}

	uint64_t gpu_start_ns = timestamps[0];
	uint64_t gpu_end_ns = timestamps[1];


	/*
	 * Done
	 */

	*out_gpu_start_ns = gpu_start_ns;
	*out_gpu_end_ns = gpu_end_ns;

	return true;
}

bool
render_resources_get_duration(struct render_resources *r, uint64_t *out_gpu_duration_ns)
{
	struct vk_bundle *vk = r->vk;
	VkResult ret = VK_SUCCESS;

	/*
	 * Query how long things took.
	 */

	// No wait, see render_resources_get_timestamps.
	VkQueryResultFlags flags = VK_QUERY_RESULT_64_BIT;
	uint64_t timestamps[2] = {0};

	ret = vk->vkGetQueryPoolResults( //
	    vk->device,                  // device
	    r->query_pool,               // queryPool
	    0,                           // firstQuery
	    2,                           // queryCount
	    sizeof(uint64_t) * 2,        // dataSize
	    timestamps,                  // pData
	    sizeof(uint64_t),            // stride
	    flags);                      // flags

	if (ret != VK_SUCCESS) {
		return false;
	}


	/*
	 * Convert from ticks to nanoseconds
	 */

	double duration_ticks = (double)(timestamps[1] - timestamps[0]);
	*out_gpu_duration_ns = (uint64_t)(duration_ticks * vk->features.timestamp_period);

	return true;
}

bool
render_resources_get_pass_durations(struct render_resources *r,
                                    uint64_t *out_composition_ns,
                                    uint64_t *out_distortion_ns,
                                    uint64_t *out_ingest_ns,
                                    uint64_t *out_warp_ns)
{
	if (!r->gpu_pass_timing) {
		return false;
	}
	uint64_t ticks[7] = {0};
	struct vk_bundle *vk = r->vk;
	VkResult ret = vk->vkGetQueryPoolResults(vk->device, r->query_pool, 2, r->gpu_mesh_mode ? 7 : 4,
	                                         sizeof(ticks), ticks,
	                                         sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
	if (ret != VK_SUCCESS) {
		return false;
	}
	*out_ingest_ns = (uint64_t)((double)(ticks[5] - ticks[4]) * vk->features.timestamp_period);
	*out_warp_ns = (uint64_t)((double)(ticks[6] - ticks[5]) * vk->features.timestamp_period);
	*out_composition_ns = (uint64_t)((double)(ticks[1] - ticks[0]) * vk->features.timestamp_period);
	*out_distortion_ns = (uint64_t)((double)(ticks[3] - ticks[2]) * vk->features.timestamp_period);
	return true;
}


/*
 *
 * 'Exported' scratch functions.
 *
 */

bool
render_scratch_images_ensure(struct render_resources *r, struct render_scratch_images *rsi, VkExtent2D extent)
{
	if (rsi->extent.width == extent.width &&         //
	    rsi->extent.height == extent.height &&       //
	    rsi->color[0].srgb_view != VK_NULL_HANDLE && //
	    rsi->color[0].unorm_view != VK_NULL_HANDLE) {
		return true;
	}

	render_scratch_images_fini(r, rsi);

	for (uint32_t i = 0; i < r->view_count; i++) {
		bool bret = create_scratch_image_and_view( //
		    r->vk,                                 //
		    extent,                                //
		    &rsi->color[i]);                       //
		if (!bret) {
			render_scratch_images_fini(r, rsi);
			return false;
		}
	}

	rsi->extent = extent;

	return true;
}

void
render_scratch_images_fini(struct render_resources *r, struct render_scratch_images *rsi)
{
	struct vk_bundle *vk = r->vk;

	for (uint32_t i = 0; i < r->view_count; i++) {
		teardown_scratch_color_image(vk, &rsi->color[i]);
	}

	U_ZERO(&rsi->extent);
}
