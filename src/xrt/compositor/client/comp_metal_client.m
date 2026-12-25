// Copyright 2026, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Metal client side glue to compositor implementation.
 * @author OpenAI
 * @ingroup comp_client
 */

#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

#include "client/comp_metal_client.h"
#include "xrt/xrt_config_build.h"
#include "comp_metal_foveation_cache.h"
#include "os/os_time.h"
#include "util/comp_swapchain.h"
#ifdef XRT_MODULE_COMPOSITOR_UTIL
#include "util/comp_swapchain_gpu_reuse.h"
#endif
#include "util/u_debug.h"
#include "util/u_handles.h"
#include "xrt/xrt_allocation_collection_native.h"
#include "util/u_timing_trace.h"

#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

DEBUG_GET_ONCE_BOOL_OPTION(log_metal_swapchain_samples, "XRT_COMPOSITOR_LOG_METAL_SWAPCHAIN_SAMPLES", false)
DEBUG_GET_ONCE_BOOL_OPTION(metal_release_timing_trace, "PSVR2_TIMING_TRACE", false)
DEBUG_GET_ONCE_BOOL_OPTION(macos_10bit, "XRT_MACOS_10BIT", false)

#define METAL_RELEASE_TRACE_WINDOW 240

struct client_metal_release_trace
{
	FILE *file;
	pthread_mutex_t mutex;
	bool mutex_initialized;
	uint64_t rows;
	uint32_t window_count;
	uint64_t wait_samples_ns[METAL_RELEASE_TRACE_WINDOW];
	uint64_t wait_sum_ns;
	uint64_t total_sum_ns;
	uint64_t total_min_ns;
	uint64_t total_max_ns;
	uint32_t over_4_17_ms;
	uint32_t over_8_34_ms;
	uint32_t over_12_50_ms;
};

struct client_metal_release_sample
{
	uint64_t swapchain_id;
	uint32_t image_index;
	uint64_t barrier_entry_ns;
	uint64_t command_buffer_created_ns;
	uint64_t before_commit_ns;
	uint64_t after_commit_ns;
	uint64_t after_wait_ns;
	int64_t metal_status;
	double gpu_start_time_s;
	double gpu_end_time_s;
	uint64_t gpu_duration_ns;
};


struct client_metal_compositor;

struct client_metal_swapchain
{
	struct xrt_swapchain_metal base;
	struct xrt_swapchain_native *xscn;
	struct xrt_image_native native_images[XRT_MAX_SWAPCHAIN_IMAGES];
	struct client_metal_compositor *c;
	struct comp_metal_foveation_cache foveation;
	uint64_t debug_release_count;
};

struct client_metal_compositor
{
	struct xrt_compositor_metal base;
	struct xrt_compositor_native *xcn;
	id<MTLDevice> device;
	id<MTLCommandQueue> command_queue;
	struct client_metal_release_trace release_trace;
};

static inline struct client_metal_swapchain *
client_metal_swapchain(struct xrt_swapchain *xsc)
{
	return (struct client_metal_swapchain *)xsc;
}

static inline struct client_metal_compositor *
client_metal_compositor(struct xrt_compositor *xc)
{
	return (struct client_metal_compositor *)xc;
}

static inline struct xrt_swapchain *
to_native_swapchain(struct xrt_swapchain *xsc)
{
	return &client_metal_swapchain(xsc)->xscn->base;
}

struct xrt_swapchain_native *
client_metal_swapchain_get_native(struct xrt_swapchain_metal *swapchain)
{
	return client_metal_swapchain(&swapchain->base)->xscn;
}

static inline struct xrt_compositor *
to_native_compositor(struct xrt_compositor *xc)
{
	return &client_metal_compositor(xc)->xcn->base;
}

static int
compare_u64(const void *a, const void *b)
{
	const uint64_t lhs = *(const uint64_t *)a;
	const uint64_t rhs = *(const uint64_t *)b;
	return (lhs > rhs) - (lhs < rhs);
}

static double
release_trace_ns_to_ms(uint64_t ns)
{
	return (double)ns / 1000000.0;
}

static void
client_metal_release_trace_reset_window(struct client_metal_release_trace *trace)
{
	trace->window_count = 0;
	trace->wait_sum_ns = 0;
	trace->total_sum_ns = 0;
	trace->total_min_ns = UINT64_MAX;
	trace->total_max_ns = 0;
	trace->over_4_17_ms = 0;
	trace->over_8_34_ms = 0;
	trace->over_12_50_ms = 0;
}

static void
client_metal_release_trace_open(struct client_metal_compositor *c)
{
	if (!debug_get_bool_option_metal_release_timing_trace()) {
		return;
	}

	c->release_trace.file = u_timing_trace_open("metal_release_barrier", 64 * 1024);
	if (c->release_trace.file == NULL) {
		return;
	}

	if (pthread_mutex_init(&c->release_trace.mutex, NULL) != 0) {
		U_LOG_W("Could not initialize Metal release-barrier timing trace mutex");
		fclose(c->release_trace.file);
		c->release_trace.file = NULL;
		return;
	}
	c->release_trace.mutex_initialized = true;
	client_metal_release_trace_reset_window(&c->release_trace);

	fputs(
	    "sequence,swapchain_id,image_index,barrier_entry_ns,command_buffer_created_ns,before_commit_ns,"
	    "after_commit_ns,after_wait_ns,create_duration_ns,commit_duration_ns,wait_duration_ns,"
	    "total_barrier_duration_ns,metal_status,gpu_start_time_s,gpu_end_time_s,gpu_duration_ns\n",
	    c->release_trace.file);
	if (!u_timing_trace_fully_buffered()) {
		fflush(c->release_trace.file);
	}
}

static void
client_metal_release_trace_close(struct client_metal_compositor *c)
{
	struct client_metal_release_trace *trace = &c->release_trace;
	if (!trace->mutex_initialized) {
		return;
	}

	pthread_mutex_lock(&trace->mutex);
	if (trace->file != NULL) {
		fflush(trace->file);
		fclose(trace->file);
		trace->file = NULL;
	}
	pthread_mutex_unlock(&trace->mutex);
	pthread_mutex_destroy(&trace->mutex);
	trace->mutex_initialized = false;
}

static void
client_metal_release_trace_log_window(struct client_metal_release_trace *trace)
{
	uint64_t sorted[METAL_RELEASE_TRACE_WINDOW];
	memcpy(sorted, trace->wait_samples_ns, sizeof(sorted));
	qsort(sorted, METAL_RELEASE_TRACE_WINDOW, sizeof(sorted[0]), compare_u64);

	const uint32_t p95_index = (95 * METAL_RELEASE_TRACE_WINDOW + 99) / 100 - 1;
	const uint32_t p99_index = (99 * METAL_RELEASE_TRACE_WINDOW + 99) / 100 - 1;
	const uint64_t wait_average_ns = trace->wait_sum_ns / METAL_RELEASE_TRACE_WINDOW;
	const uint64_t total_average_ns = trace->total_sum_ns / METAL_RELEASE_TRACE_WINDOW;

	U_LOG_I(
	    "Metal app-queue release barrier: average %.3fms, min %.3fms, max %.3fms, p95 %.3fms, p99 %.3fms, >4.17ms "
	    "%u/%u, >8.34ms %u/%u, >12.50ms %u/%u",
	    release_trace_ns_to_ms(wait_average_ns), release_trace_ns_to_ms(sorted[0]),
	    release_trace_ns_to_ms(sorted[METAL_RELEASE_TRACE_WINDOW - 1]), release_trace_ns_to_ms(sorted[p95_index]),
	    release_trace_ns_to_ms(sorted[p99_index]), trace->over_4_17_ms, METAL_RELEASE_TRACE_WINDOW,
	    trace->over_8_34_ms, METAL_RELEASE_TRACE_WINDOW, trace->over_12_50_ms, METAL_RELEASE_TRACE_WINDOW);

	if (total_average_ns > wait_average_ns + 50000) {
		U_LOG_I(
		    "Metal app-queue release barrier total: average %.3fms, min %.3fms, max %.3fms (+%.3fms average "
		    "outside wait)",
		    release_trace_ns_to_ms(total_average_ns), release_trace_ns_to_ms(trace->total_min_ns),
		    release_trace_ns_to_ms(trace->total_max_ns),
		    release_trace_ns_to_ms(total_average_ns - wait_average_ns));
	}
}

static void
client_metal_release_trace_record(struct client_metal_compositor *c, const struct client_metal_release_sample *sample)
{
	struct client_metal_release_trace *trace = &c->release_trace;
	if (trace->file == NULL || !trace->mutex_initialized) {
		return;
	}

	const uint64_t create_duration_ns = sample->command_buffer_created_ns >= sample->barrier_entry_ns
	                                        ? sample->command_buffer_created_ns - sample->barrier_entry_ns
	                                        : 0;
	const uint64_t commit_duration_ns =
	    sample->after_commit_ns >= sample->before_commit_ns && sample->before_commit_ns != 0
	        ? sample->after_commit_ns - sample->before_commit_ns
	        : 0;
	const uint64_t wait_duration_ns =
	    sample->after_wait_ns >= sample->after_commit_ns && sample->after_commit_ns != 0
	        ? sample->after_wait_ns - sample->after_commit_ns
	        : 0;
	const uint64_t total_duration_ns =
	    sample->after_wait_ns >= sample->barrier_entry_ns && sample->after_wait_ns != 0
	        ? sample->after_wait_ns - sample->barrier_entry_ns
	        : 0;

	pthread_mutex_lock(&trace->mutex);
	if (trace->file == NULL) {
		pthread_mutex_unlock(&trace->mutex);
		return;
	}

	const uint64_t sequence = ++trace->rows;
	fprintf(trace->file, "%llu,%llu,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%lld,%.9f,%.9f,%llu\n",
	        (unsigned long long)sequence, (unsigned long long)sample->swapchain_id, sample->image_index,
	        (unsigned long long)sample->barrier_entry_ns, (unsigned long long)sample->command_buffer_created_ns,
	        (unsigned long long)sample->before_commit_ns, (unsigned long long)sample->after_commit_ns,
	        (unsigned long long)sample->after_wait_ns, (unsigned long long)create_duration_ns,
	        (unsigned long long)commit_duration_ns, (unsigned long long)wait_duration_ns,
	        (unsigned long long)total_duration_ns, (long long)sample->metal_status, sample->gpu_start_time_s,
	        sample->gpu_end_time_s, (unsigned long long)sample->gpu_duration_ns);

	if (sample->after_wait_ns != 0) {
		const uint32_t slot = trace->window_count++;
		trace->wait_samples_ns[slot] = wait_duration_ns;
		trace->wait_sum_ns += wait_duration_ns;
		trace->total_sum_ns += total_duration_ns;
		if (total_duration_ns < trace->total_min_ns) {
			trace->total_min_ns = total_duration_ns;
		}
		if (total_duration_ns > trace->total_max_ns) {
			trace->total_max_ns = total_duration_ns;
		}
		if (wait_duration_ns > 4170000) {
			trace->over_4_17_ms++;
		}
		if (wait_duration_ns > 8340000) {
			trace->over_8_34_ms++;
		}
		if (wait_duration_ns > 12500000) {
			trace->over_12_50_ms++;
		}

		if (trace->window_count == METAL_RELEASE_TRACE_WINDOW) {
			client_metal_release_trace_log_window(trace);
			client_metal_release_trace_reset_window(trace);
		}
	}

	if (!u_timing_trace_fully_buffered() && (trace->rows % METAL_RELEASE_TRACE_WINDOW == 0)) {
		fflush(trace->file);
	}
	pthread_mutex_unlock(&trace->mutex);
}

static int64_t
vk_format_to_metal(uint32_t format)
{
	switch (format) {
	case 37: return MTLPixelFormatRGBA8Unorm;             // VK_FORMAT_R8G8B8A8_UNORM
	case 43: return MTLPixelFormatRGBA8Unorm_sRGB;        // VK_FORMAT_R8G8B8A8_SRGB
	case 44: return MTLPixelFormatBGRA8Unorm;             // VK_FORMAT_B8G8R8A8_UNORM
	case 50: return MTLPixelFormatBGRA8Unorm_sRGB;        // VK_FORMAT_B8G8R8A8_SRGB
	case 64: return MTLPixelFormatBGR10A2Unorm;           // VK_FORMAT_A2B10G10R10_UNORM_PACK32
	case 124: return MTLPixelFormatDepth16Unorm;          // VK_FORMAT_D16_UNORM
	case 126: return MTLPixelFormatDepth32Float;          // VK_FORMAT_D32_SFLOAT
	case 130: return MTLPixelFormatDepth32Float_Stencil8; // VK_FORMAT_D32_SFLOAT_S8_UINT
	default: return 0;
	}
}

static uint32_t
metal_format_to_vk(int64_t format)
{
	switch ((MTLPixelFormat)format) {
	case MTLPixelFormatRGBA8Unorm: return 37;             // VK_FORMAT_R8G8B8A8_UNORM
	case MTLPixelFormatRGBA8Unorm_sRGB: return 43;        // VK_FORMAT_R8G8B8A8_SRGB
	case MTLPixelFormatBGRA8Unorm: return 44;             // VK_FORMAT_B8G8R8A8_UNORM
	case MTLPixelFormatBGRA8Unorm_sRGB: return 50;        // VK_FORMAT_B8G8R8A8_SRGB
	case MTLPixelFormatBGR10A2Unorm: return 64;           // VK_FORMAT_A2B10G10R10_UNORM_PACK32
	case MTLPixelFormatDepth16Unorm: return 124;          // VK_FORMAT_D16_UNORM
	case MTLPixelFormatDepth32Float: return 126;          // VK_FORMAT_D32_SFLOAT
	case MTLPixelFormatDepth32Float_Stencil8: return 130; // VK_FORMAT_D32_SFLOAT_S8_UINT
	case MTLPixelFormatRGBA16Unorm: return 91;
	case MTLPixelFormatRGBA16Float: return 97;
	case MTLPixelFormatR32Float: return 100;
	default: return 0;
	}
}

static MTLTextureUsage
usage_flags_to_metal(enum xrt_swapchain_usage_bits bits)
{
	MTLTextureUsage usage = MTLTextureUsageUnknown;

	if ((bits & XRT_SWAPCHAIN_USAGE_COLOR) != 0 || (bits & XRT_SWAPCHAIN_USAGE_DEPTH_STENCIL) != 0) {
		usage |= MTLTextureUsageRenderTarget;
	}
	if ((bits & XRT_SWAPCHAIN_USAGE_SAMPLED) != 0 || (bits & XRT_SWAPCHAIN_USAGE_UNORDERED_ACCESS) != 0) {
		usage |= MTLTextureUsageShaderRead;
	}
	if ((bits & XRT_SWAPCHAIN_USAGE_UNORDERED_ACCESS) != 0) {
		usage |= MTLTextureUsageShaderWrite;
	}
	if ((bits & XRT_SWAPCHAIN_USAGE_MUTABLE_FORMAT) != 0) {
		usage |= MTLTextureUsagePixelFormatView;
	}

	return usage;
}

static const char *
metal_texture_type_string(MTLTextureType type)
{
	switch (type) {
	case MTLTextureType2D: return "2D";
	case MTLTextureType2DArray: return "2DArray";
	default: return "unknown";
	}
}

static void
client_metal_log_iosurface_info(uint32_t image_index, IOSurfaceRef surface)
{
	U_LOG_I(
	    "Metal swapchain IOSurface image=%u id=%u size=%zux%zu bpr=%zu bpe=%zu alloc=%zu planes=%zu "
	    "pixel_format=0x%08x",
	    image_index, (unsigned)IOSurfaceGetID(surface), IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
	    IOSurfaceGetBytesPerRow(surface), IOSurfaceGetBytesPerElement(surface), IOSurfaceGetAllocSize(surface),
	    IOSurfaceGetPlaneCount(surface), (unsigned)IOSurfaceGetPixelFormat(surface));
}

static void
client_metal_swapchain_destroy(struct xrt_swapchain *xsc)
{
	struct client_metal_swapchain *sc = client_metal_swapchain(xsc);

	comp_metal_foveation_cache_destroy(&sc->foveation);

	for (uint32_t i = 0; i < sc->base.base.image_count; i++) {
		id<MTLTexture> texture = (__bridge id<MTLTexture>)sc->base.images[i];
		u_graphics_buffer_unref(&sc->native_images[i].handle);
		if (texture != nil) {
			[texture release];
			sc->base.images[i] = NULL;
		}
	}

	xrt_swapchain_native_reference(&sc->xscn, NULL);

	free(sc);
}

static xrt_result_t
client_metal_swapchain_set_foveation(struct xrt_swapchain *xsc, const struct xrt_foveation_state *state)
{
	struct client_metal_swapchain *sc = client_metal_swapchain(xsc);
	return comp_metal_foveation_cache_set(&sc->foveation, state);
}

static xrt_result_t
client_metal_swapchain_get_foveation_state(struct xrt_swapchain_metal *xscm,
                                           uint32_t view_index,
                                           uint32_t array_layer,
                                           struct xrt_metal_foveation_state *out_state)
{
	struct client_metal_swapchain *sc = (struct client_metal_swapchain *)xscm;
	return comp_metal_foveation_cache_get(&sc->foveation, view_index, array_layer, out_state);
}

static xrt_result_t
client_metal_swapchain_get_packed_foveation_state(struct xrt_swapchain_metal *xscm,
                                                  const struct xrt_metal_foveation_view_layout *views,
                                                  uint32_t view_count,
                                                  uint32_t array_layer,
                                                  struct xrt_metal_foveation_state *out_state)
{
	struct client_metal_swapchain *sc = (struct client_metal_swapchain *)xscm;
	return comp_metal_foveation_cache_get_packed(&sc->foveation, views, view_count, array_layer, out_state);
}

static xrt_result_t
client_metal_swapchain_lookup_packed_foveation_state(struct xrt_swapchain_metal *xscm,
                                                     const struct xrt_metal_foveation_view_layout *views,
                                                     uint32_t view_count,
                                                     uint32_t array_layer,
                                                     uint32_t width,
                                                     uint32_t height,
                                                     struct xrt_metal_foveation_state *out_state)
{
	struct client_metal_swapchain *sc = (struct client_metal_swapchain *)xscm;
	return comp_metal_foveation_cache_lookup_extent(&sc->foveation, views, view_count, array_layer, width, height,
	                                                out_state);
}

static xrt_result_t
client_metal_swapchain_get_image_foveation_state(struct xrt_swapchain_metal *xscm,
                                                 uint32_t image_index,
                                                 uint32_t array_layer,
                                                 struct xrt_metal_foveation_state *out_state)
{
	struct client_metal_swapchain *sc = (struct client_metal_swapchain *)xscm;
	return comp_metal_foveation_cache_get_image(&sc->foveation, image_index, array_layer, out_state);
}

static xrt_result_t
client_metal_swapchain_acquire_image(struct xrt_swapchain *xsc, uint32_t *out_index)
{
	return xrt_swapchain_acquire_image(to_native_swapchain(xsc), out_index);
}

static xrt_result_t
client_metal_swapchain_wait_image(struct xrt_swapchain *xsc, int64_t timeout_ns, uint32_t index)
{
	return xrt_swapchain_wait_image(to_native_swapchain(xsc), timeout_ns, index);
}

static void
client_metal_swapchain_log_iosurface_sample(struct client_metal_swapchain *sc, uint32_t index);

static xrt_result_t
client_metal_swapchain_barrier_image(struct xrt_swapchain *xsc, enum xrt_barrier_direction direction, uint32_t index)
{
	struct client_metal_swapchain *sc = client_metal_swapchain(xsc);

	if (direction == XRT_BARRIER_TO_COMP) {
		const bool trace_enabled = sc->c->release_trace.file != NULL;
		struct client_metal_release_sample sample = {
		    .swapchain_id = sc->xscn->limited_unique_id.data,
		    .image_index = index,
		    .barrier_entry_ns = trace_enabled ? os_monotonic_get_ns() : 0,
		    .metal_status = -1,
		};

		// Commands submitted to a Metal command queue execute in order. Waiting
		// for this empty command buffer therefore makes all application rendering
		// queued before xrReleaseSwapchainImage visible in the shared Metal/Vulkan
		// resource before the Vulkan compositor accesses it.
		@autoreleasepool {
			id<MTLCommandBuffer> command_buffer = [sc->c->command_queue commandBuffer];
			if (trace_enabled) {
				sample.command_buffer_created_ns = os_monotonic_get_ns();
			}
			if (command_buffer == nil) {
				if (trace_enabled) {
					client_metal_release_trace_record(sc->c, &sample);
				}
				return XRT_ERROR_ALLOCATION;
			}

			if (trace_enabled) {
				sample.before_commit_ns = os_monotonic_get_ns();
			}
			[command_buffer commit];
			if (trace_enabled) {
				sample.after_commit_ns = os_monotonic_get_ns();
			}
			[command_buffer waitUntilCompleted];
			if (trace_enabled) {
				sample.after_wait_ns = os_monotonic_get_ns();
			}

			MTLCommandBufferStatus status = [command_buffer status];
			if (trace_enabled) {
				sample.metal_status = (int64_t)status;
				sample.gpu_start_time_s = [command_buffer GPUStartTime];
				sample.gpu_end_time_s = [command_buffer GPUEndTime];
				if (sample.gpu_start_time_s > 0.0 && sample.gpu_end_time_s >= sample.gpu_start_time_s) {
					sample.gpu_duration_ns =
					    (uint64_t)((sample.gpu_end_time_s - sample.gpu_start_time_s) *
					                   1000000000.0 +
					               0.5);
				}
				client_metal_release_trace_record(sc->c, &sample);
			}

			if (status == MTLCommandBufferStatusError) {
				return XRT_ERROR_NATIVE_HANDLE_FENCE_ERROR;
			}
		}

		client_metal_swapchain_log_iosurface_sample(sc, index);
	}

	struct xrt_swapchain *native_xsc = to_native_swapchain(xsc);
	if (native_xsc->barrier_image == NULL) {
		return XRT_SUCCESS;
	}

	return xrt_swapchain_barrier_image(native_xsc, direction, index);
}

static void
client_metal_swapchain_log_iosurface_sample(struct client_metal_swapchain *sc, uint32_t index)
{
	if (!debug_get_bool_option_log_metal_swapchain_samples()) {
		return;
	}

	if (index >= sc->base.base.image_count) {
		return;
	}

	sc->debug_release_count++;
	if (sc->debug_release_count > 5 && (sc->debug_release_count % 120) != 0) {
		return;
	}

	IOSurfaceRef surface = sc->native_images[index].handle;
	if (!xrt_graphics_buffer_is_valid(surface)) {
		return;
	}

	const size_t bytes_per_element = IOSurfaceGetBytesPerElement(surface);
	const size_t bytes_per_row = IOSurfaceGetBytesPerRow(surface);
	const size_t width = IOSurfaceGetWidth(surface);
	const size_t height = IOSurfaceGetHeight(surface);
	if (bytes_per_element < 4 || bytes_per_row < bytes_per_element || width == 0 || height == 0) {
		return;
	}

	kern_return_t lock_result = IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
	if (lock_result != KERN_SUCCESS) {
		return;
	}

	const uint8_t *base = IOSurfaceGetBaseAddress(surface);
	if (base == NULL) {
		IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
		return;
	}

	const size_t center_x = width / 2;
	const size_t center_y = height / 2;
	const uint8_t *texel0 = base;
	const uint8_t *texel_center = base + (center_y * bytes_per_row) + (center_x * bytes_per_element);

	U_LOG_RAW("metal-iosurface swapchain=%llu image=%u surface=%u bpe=%zu rgba0=(%u,%u,%u,%u) rgbaC=(%u,%u,%u,%u)",
	          (unsigned long long)sc->xscn->limited_unique_id.data, index, (unsigned)IOSurfaceGetID(surface),
	          bytes_per_element, (unsigned)texel0[0], (unsigned)texel0[1], (unsigned)texel0[2], (unsigned)texel0[3],
	          (unsigned)texel_center[0], (unsigned)texel_center[1], (unsigned)texel_center[2],
	          (unsigned)texel_center[3]);

	IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
}

static xrt_result_t
client_metal_swapchain_release_image(struct xrt_swapchain *xsc, uint32_t index)
{
	xrt_result_t xret = xrt_swapchain_release_image(to_native_swapchain(xsc), index);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	// The released image now carries the map it was rendered with.
	return comp_metal_foveation_cache_bind_released_image(&client_metal_swapchain(xsc)->foveation, index);
}

static xrt_result_t
client_metal_compositor_get_swapchain_create_properties(struct xrt_compositor *xc,
                                                        const struct xrt_swapchain_create_info *info,
                                                        struct xrt_swapchain_create_properties *xsccp)
{
	struct xrt_swapchain_create_info native_info = *info;
	native_info.format = metal_format_to_vk(info->format);
	if (native_info.format == 0) {
		return XRT_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
	}

	return xrt_comp_get_swapchain_create_properties(to_native_compositor(xc), &native_info, xsccp);
}

static xrt_result_t
client_metal_compositor_create_swapchain(struct xrt_compositor *xc,
                                         const struct xrt_swapchain_create_info *info,
                                         struct xrt_swapchain **out_xsc)
{
	struct client_metal_compositor *c = client_metal_compositor(xc);
	if (info->face_count != 1) {
		U_LOG_W("Metal swapchain face_count=%u is not supported (array_size=%u)", info->face_count,
		        info->array_size);
		return XRT_ERROR_SWAPCHAIN_FLAG_VALID_BUT_UNSUPPORTED;
	}

	uint32_t vk_format = metal_format_to_vk(info->format);
	if (vk_format == 0) {
		return XRT_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
	}

	const bool depth_swapchain = (info->bits & XRT_SWAPCHAIN_USAGE_DEPTH_STENCIL) != 0;
	const bool direct_metal_texture = info->array_size > 1 || depth_swapchain;
	MTLTextureType texture_type = info->array_size > 1 ? MTLTextureType2DArray : MTLTextureType2D;
	MTLTextureUsage texture_usage = usage_flags_to_metal(info->bits);
	const char *path = direct_metal_texture ? "vk-ext-metal-objects" : "iosurface-2d";
	U_LOG_I(
	    "Metal swapchain create: path=%s size=%ux%u array_size=%u face_count=%u mip_count=%u sample_count=%u "
	    "vk_format=%u metal_format=%lld texture_type=%s(%lu) expected_usage=0x%lx",
	    path, info->width, info->height, info->array_size, info->face_count, info->mip_count, info->sample_count,
	    vk_format, (long long)info->format, metal_texture_type_string(texture_type), (unsigned long)texture_type,
	    (unsigned long)texture_usage);

	struct xrt_swapchain_create_info native_info = *info;
	native_info.format = vk_format;

	struct xrt_swapchain_create_properties xsccp = XRT_STRUCT_INIT;
	xrt_result_t xret = xrt_comp_get_swapchain_create_properties(&c->xcn->base, &native_info, &xsccp);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Metal swapchain native create-properties failed: result=%d array_size=%u vk_format=%u", xret,
		        info->array_size, vk_format);
		return xret;
	}

	native_info.bits |= xsccp.extra_bits;

	struct xrt_swapchain_native *xscn = NULL;
	xret = xrt_comp_native_create_swapchain(c->xcn, &native_info, &xscn);
	if (xret != XRT_SUCCESS) {
		U_LOG_E(
		    "Metal swapchain native Vulkan allocation failed: result=%d size=%ux%u array_size=%u face_count=%u "
		    "mip_count=%u sample_count=%u vk_format=%u bits=0x%x",
		    xret, info->width, info->height, info->array_size, info->face_count, info->mip_count,
		    info->sample_count, vk_format, native_info.bits);
		return xret;
	}
	U_LOG_I("Metal swapchain native Vulkan allocation succeeded: path=%s images=%u array_size=%u vk_format=%u",
	        path, xscn->base.image_count, info->array_size, vk_format);

#ifdef XRT_MODULE_COMPOSITOR_UTIL
	// Protect the ordinary local Metal path too, including direct-wrapper fallback.
	// Remote swapchains are proxies; their service already installs this guard.
	if (!c->xcn->is_remote) {
		xret = comp_swapchain_gpu_reuse_enable(&xscn->base);
		if (xret != XRT_SUCCESS) {
			U_LOG_E("Failed to enable local Metal swapchain GPU reuse tracking: result=%d", xret);
			xrt_swapchain_native_reference(&xscn, NULL);
			return xret;
		}
	}
#endif

	struct client_metal_swapchain *sc = calloc(1, sizeof(*sc));
	if (sc == NULL) {
		xrt_swapchain_native_reference(&xscn, NULL);
		return XRT_ERROR_ALLOCATION;
	}

	sc->base.base.destroy = client_metal_swapchain_destroy;
	sc->base.base.acquire_image = client_metal_swapchain_acquire_image;
	sc->base.base.wait_image = client_metal_swapchain_wait_image;
	sc->base.base.barrier_image = client_metal_swapchain_barrier_image;
	sc->base.base.release_image = client_metal_swapchain_release_image;
	sc->base.base.set_foveation = client_metal_swapchain_set_foveation;
	sc->base.base.foveation_capabilities =
	    XRT_FOVEATION_CAPABILITY_FIXED | XRT_FOVEATION_CAPABILITY_DYNAMIC | XRT_FOVEATION_CAPABILITY_EYE_TRACKED;
	sc->base.get_foveation_metal_state = client_metal_swapchain_get_foveation_state;
	sc->base.get_foveation_metal_packed_state = client_metal_swapchain_get_packed_foveation_state;
	sc->base.lookup_foveation_metal_packed_state = client_metal_swapchain_lookup_packed_foveation_state;
	sc->base.get_foveation_metal_image_state = client_metal_swapchain_get_image_foveation_state;
	sc->base.base.reference.count = 1;
	sc->base.base.image_count = xscn->base.image_count;
	sc->xscn = xscn;
	sc->c = c;
	if (!comp_metal_foveation_cache_init(&sc->foveation, (__bridge void *)c->device, info->width, info->height,
	                                     info->array_size, sc->base.base.image_count)) {
		client_metal_swapchain_destroy(&sc->base.base);
		return XRT_ERROR_ALLOCATION;
	}

	if (direct_metal_texture) {
		for (uint32_t i = 0; i < xscn->base.image_count; i++) {
			void *raw_texture = NULL;
			VkImage vk_image = VK_NULL_HANDLE;
			VkResult vk_ret = comp_swapchain_export_metal_texture(xscn, i, &raw_texture, &vk_image);
			if (vk_ret != VK_SUCCESS || raw_texture == NULL) {
				U_LOG_E(
				    "Metal direct swapchain export failed: image=%u vk_image=%p helper_result=%d; "
				    "vkExportMetalObjectsEXT returns void and produced no MTLTexture",
				    i, (void *)vk_image, (int)vk_ret);
				client_metal_swapchain_destroy(&sc->base.base);
				return XRT_ERROR_VULKAN;
			}

			id<MTLTexture> texture = (__bridge id<MTLTexture>)raw_texture;
			if (texture.textureType != texture_type ||
			    (info->array_size > 1 && texture.arrayLength != info->array_size)) {
				U_LOG_E(
				    "Metal direct swapchain export incompatible: image=%u vk_image=%p texture=%p "
				    "type=%s(%lu) expected_type=%s(%lu) array_length=%lu expected_array_size=%u",
				    i, (void *)vk_image, (__bridge void *)texture,
				    metal_texture_type_string(texture.textureType), (unsigned long)texture.textureType,
				    metal_texture_type_string(texture_type), (unsigned long)texture_type,
				    (unsigned long)texture.arrayLength, info->array_size);
				client_metal_swapchain_destroy(&sc->base.base);
				return XRT_ERROR_SWAPCHAIN_FLAG_VALID_BUT_UNSUPPORTED;
			}

			if (texture.width != info->width || texture.height != info->height ||
			    texture.mipmapLevelCount != info->mip_count ||
			    texture.pixelFormat != (MTLPixelFormat)info->format) {
				U_LOG_E(
				    "Metal direct swapchain export geometry/format mismatch: image=%u vk_image=%p "
				    "texture=%p size=%lux%lu expected=%ux%u mip_levels=%lu expected_mips=%u "
				    "pixel_format=%lu expected_format=%lld",
				    i, (void *)vk_image, (__bridge void *)texture, (unsigned long)texture.width,
				    (unsigned long)texture.height, info->width, info->height,
				    (unsigned long)texture.mipmapLevelCount, info->mip_count,
				    (unsigned long)texture.pixelFormat, (long long)info->format);
				client_metal_swapchain_destroy(&sc->base.base);
				return XRT_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
			}

			MTLTextureUsage required_usage = texture_usage;
			if ((texture.usage & required_usage) != required_usage) {
				U_LOG_E(
				    "Metal direct swapchain export usage mismatch: image=%u vk_image=%p texture=%p "
				    "actual_usage=0x%lx required_usage=0x%lx",
				    i, (void *)vk_image, (__bridge void *)texture, (unsigned long)texture.usage,
				    (unsigned long)required_usage);
				client_metal_swapchain_destroy(&sc->base.base);
				return XRT_ERROR_SWAPCHAIN_FLAG_VALID_BUT_UNSUPPORTED;
			}

			// VkExportMetalTextureInfoEXT exposes an unretained Objective-C object.
			// Retain it while the client wrapper exposes it to the OpenXR app.
			texture = [texture retain];
			sc->base.images[i] = (__bridge void *)texture;

			U_LOG_I(
			    "Metal swapchain texture: path=vk-ext-metal-objects image=%u vk_image=%p texture=%p "
			    "type=%s(%lu) size=%lux%lu array_length=%lu mip_levels=%lu sample_count=%lu "
			    "pixel_format=%lu usage=0x%lx",
			    i, (void *)vk_image, (__bridge void *)texture,
			    metal_texture_type_string(texture.textureType), (unsigned long)texture.textureType,
			    (unsigned long)texture.width, (unsigned long)texture.height,
			    (unsigned long)texture.arrayLength, (unsigned long)texture.mipmapLevelCount,
			    (unsigned long)texture.sampleCount, (unsigned long)texture.pixelFormat,
			    (unsigned long)texture.usage);
		}
	} else {
		if (xscn->xac == NULL || xscn->xac->image_count != xscn->base.image_count) {
			client_metal_swapchain_destroy(&sc->base.base);
			return XRT_ERROR_ALLOCATION;
		}
		xret = xrt_allocation_collection_get_native_images(xscn->xac, sc->native_images);
		if (xret != XRT_SUCCESS) {
			client_metal_swapchain_destroy(&sc->base.base);
			return xret;
		}
		MTLTextureDescriptor *descriptor =
		    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)info->format
		                                                       width:info->width
		                                                      height:info->height
		                                                   mipmapped:info->mip_count > 1];
		descriptor.usage = texture_usage;

		for (uint32_t i = 0; i < xscn->base.image_count; i++) {
			IOSurfaceRef surface = sc->native_images[i].handle;
			if (!xrt_graphics_buffer_is_valid(surface)) {
				U_LOG_E(
				    "Metal swapchain native image %u has an invalid IOSurface handle (array_size=%u)",
				    i, info->array_size);
				client_metal_swapchain_destroy(&sc->base.base);
				return XRT_ERROR_ALLOCATION;
			}

			client_metal_log_iosurface_info(i, surface);

			id<MTLTexture> texture = [c->device newTextureWithDescriptor:descriptor
			                                                   iosurface:surface
			                                                       plane:0];
			if (texture == nil) {
				U_LOG_E(
				    "Metal IOSurface texture creation failed: image=%u array_size=%u "
				    "texture_type=%s(%lu) metal_format=%lld usage=0x%lx IOSurface{id=%u size=%zux%zu "
				    "bpr=%zu bpe=%zu alloc=%zu planes=%zu pixel_format=0x%08x}",
				    i, info->array_size, metal_texture_type_string(descriptor.textureType),
				    (unsigned long)descriptor.textureType, (long long)descriptor.pixelFormat,
				    (unsigned long)descriptor.usage, (unsigned)IOSurfaceGetID(surface),
				    IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
				    IOSurfaceGetBytesPerRow(surface), IOSurfaceGetBytesPerElement(surface),
				    IOSurfaceGetAllocSize(surface), IOSurfaceGetPlaneCount(surface),
				    (unsigned)IOSurfaceGetPixelFormat(surface));
				client_metal_swapchain_destroy(&sc->base.base);
				return XRT_ERROR_ALLOCATION;
			}

			U_LOG_I(
			    "Metal swapchain texture: path=iosurface-2d image=%u type=%s(%lu) size=%lux%lu "
			    "array_length=%lu mip_levels=%lu sample_count=%lu pixel_format=%lu usage=0x%lx",
			    i, metal_texture_type_string(texture.textureType), (unsigned long)texture.textureType,
			    (unsigned long)texture.width, (unsigned long)texture.height,
			    (unsigned long)texture.arrayLength, (unsigned long)texture.mipmapLevelCount,
			    (unsigned long)texture.sampleCount, (unsigned long)texture.pixelFormat,
			    (unsigned long)texture.usage);
			sc->base.images[i] = (__bridge void *)texture;
		}
	}

	*out_xsc = &sc->base.base;
	return XRT_SUCCESS;
}

static xrt_result_t
client_metal_compositor_import_swapchain(struct xrt_compositor *xc,
                                         const struct xrt_swapchain_create_info *info,
                                         struct xrt_image_native *native_images,
                                         uint32_t image_count,
                                         struct xrt_swapchain **out_xsc)
{
	(void)xc;
	(void)info;
	(void)native_images;
	(void)image_count;
	(void)out_xsc;
	return XRT_ERROR_SWAPCHAIN_FLAG_VALID_BUT_UNSUPPORTED;
}

static xrt_result_t
client_metal_compositor_import_fence(struct xrt_compositor *xc,
                                     xrt_graphics_sync_handle_t handle,
                                     struct xrt_compositor_fence **out_xcf)
{
	return xrt_comp_import_fence(to_native_compositor(xc), handle, out_xcf);
}

static xrt_result_t
client_metal_compositor_create_semaphore(struct xrt_compositor *xc,
                                         xrt_graphics_sync_handle_t *out_handle,
                                         struct xrt_compositor_semaphore **out_xcsem)
{
	return xrt_comp_create_semaphore(to_native_compositor(xc), out_handle, out_xcsem);
}

static xrt_result_t
client_metal_compositor_begin_session(struct xrt_compositor *xc, const struct xrt_begin_session_info *info)
{
	return xrt_comp_begin_session(to_native_compositor(xc), info);
}

static xrt_result_t
client_metal_compositor_end_session(struct xrt_compositor *xc)
{
	return xrt_comp_end_session(to_native_compositor(xc));
}

static xrt_result_t
client_metal_compositor_predict_frame(struct xrt_compositor *xc,
                                      int64_t *out_frame_id,
                                      int64_t *out_wake_time_ns,
                                      int64_t *out_predicted_gpu_time_ns,
                                      int64_t *out_predicted_display_time_ns,
                                      int64_t *out_predicted_display_period_ns)
{
	return xrt_comp_predict_frame(to_native_compositor(xc), out_frame_id, out_wake_time_ns,
	                              out_predicted_gpu_time_ns, out_predicted_display_time_ns,
	                              out_predicted_display_period_ns);
}

static xrt_result_t
client_metal_compositor_mark_frame(struct xrt_compositor *xc,
                                   int64_t frame_id,
                                   enum xrt_compositor_frame_point point,
                                   int64_t when_ns)
{
	return xrt_comp_mark_frame(to_native_compositor(xc), frame_id, point, when_ns);
}

static xrt_result_t
client_metal_compositor_wait_frame(struct xrt_compositor *xc,
                                   int64_t *out_frame_id,
                                   int64_t *out_predicted_display_time,
                                   int64_t *out_predicted_display_period)
{
	return xrt_comp_wait_frame(to_native_compositor(xc), out_frame_id, out_predicted_display_time,
	                           out_predicted_display_period);
}

static xrt_result_t
client_metal_compositor_begin_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	return xrt_comp_begin_frame(to_native_compositor(xc), frame_id);
}

static xrt_result_t
client_metal_compositor_discard_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	return xrt_comp_discard_frame(to_native_compositor(xc), frame_id);
}

static xrt_result_t
client_metal_compositor_layer_begin(struct xrt_compositor *xc, const struct xrt_layer_frame_data *data)
{
	return xrt_comp_layer_begin(to_native_compositor(xc), data);
}

static xrt_result_t
client_metal_compositor_layer_projection(struct xrt_compositor *xc,
                                         struct xrt_device *xdev,
                                         struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                         const struct xrt_layer_data *data)
{
	struct xrt_swapchain *xscn[XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < data->view_count; i++) {
		xscn[i] = to_native_swapchain(xsc[i]);
	}
	return xrt_comp_layer_projection(to_native_compositor(xc), xdev, xscn, data);
}

static xrt_result_t
client_metal_compositor_layer_projection_depth(struct xrt_compositor *xc,
                                               struct xrt_device *xdev,
                                               struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                               struct xrt_swapchain *d_xsc[XRT_MAX_VIEWS],
                                               const struct xrt_layer_data *data)
{
	struct xrt_swapchain *xscn[XRT_MAX_VIEWS];
	struct xrt_swapchain *d_xscn[XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < data->view_count; i++) {
		xscn[i] = to_native_swapchain(xsc[i]);
		d_xscn[i] = to_native_swapchain(d_xsc[i]);
	}
	return xrt_comp_layer_projection_depth(to_native_compositor(xc), xdev, xscn, d_xscn, data);
}

static xrt_result_t
client_metal_compositor_layer_quad(struct xrt_compositor *xc,
                                   struct xrt_device *xdev,
                                   struct xrt_swapchain *xsc,
                                   const struct xrt_layer_data *data)
{
	return xrt_comp_layer_quad(to_native_compositor(xc), xdev, to_native_swapchain(xsc), data);
}

static xrt_result_t
client_metal_compositor_layer_cube(struct xrt_compositor *xc,
                                   struct xrt_device *xdev,
                                   struct xrt_swapchain *xsc,
                                   const struct xrt_layer_data *data)
{
	return xrt_comp_layer_cube(to_native_compositor(xc), xdev, to_native_swapchain(xsc), data);
}

static xrt_result_t
client_metal_compositor_layer_cylinder(struct xrt_compositor *xc,
                                       struct xrt_device *xdev,
                                       struct xrt_swapchain *xsc,
                                       const struct xrt_layer_data *data)
{
	return xrt_comp_layer_cylinder(to_native_compositor(xc), xdev, to_native_swapchain(xsc), data);
}

static xrt_result_t
client_metal_compositor_layer_equirect1(struct xrt_compositor *xc,
                                        struct xrt_device *xdev,
                                        struct xrt_swapchain *xsc,
                                        const struct xrt_layer_data *data)
{
	return xrt_comp_layer_equirect1(to_native_compositor(xc), xdev, to_native_swapchain(xsc), data);
}

static xrt_result_t
client_metal_compositor_layer_equirect2(struct xrt_compositor *xc,
                                        struct xrt_device *xdev,
                                        struct xrt_swapchain *xsc,
                                        const struct xrt_layer_data *data)
{
	return xrt_comp_layer_equirect2(to_native_compositor(xc), xdev, to_native_swapchain(xsc), data);
}

static xrt_result_t
client_metal_compositor_layer_passthrough(struct xrt_compositor *xc,
                                          struct xrt_device *xdev,
                                          const struct xrt_layer_data *data)
{
	return xrt_comp_layer_passthrough(to_native_compositor(xc), xdev, data);
}

static xrt_result_t
client_metal_compositor_layer_commit(struct xrt_compositor *xc, xrt_graphics_sync_handle_t sync_handle)
{
	return xrt_comp_layer_commit(to_native_compositor(xc), sync_handle);
}

static xrt_result_t
client_metal_compositor_layer_commit_with_semaphore(struct xrt_compositor *xc,
                                                    struct xrt_compositor_semaphore *xcsem,
                                                    uint64_t value)
{
	return xrt_comp_layer_commit_with_semaphore(to_native_compositor(xc), xcsem, value);
}

static xrt_result_t
client_metal_compositor_get_display_refresh_rate(struct xrt_compositor *xc, float *out_display_refresh_rate_hz)
{
	return xrt_comp_get_display_refresh_rate(to_native_compositor(xc), out_display_refresh_rate_hz);
}

static xrt_result_t
client_metal_compositor_request_display_refresh_rate(struct xrt_compositor *xc, float display_refresh_rate_hz)
{
	return xrt_comp_request_display_refresh_rate(to_native_compositor(xc), display_refresh_rate_hz);
}

static xrt_result_t
client_metal_compositor_set_performance_level(struct xrt_compositor *xc,
                                              enum xrt_perf_domain domain,
                                              enum xrt_perf_set_level level)
{
	return xrt_comp_set_performance_level(to_native_compositor(xc), domain, level);
}

static xrt_result_t
client_metal_compositor_get_reference_bounds_rect(struct xrt_compositor *xc,
                                                  enum xrt_reference_space_type reference_space_type,
                                                  struct xrt_vec2 *bounds)
{
	return xrt_comp_get_reference_bounds_rect(to_native_compositor(xc), reference_space_type, bounds);
}

static xrt_result_t
client_metal_compositor_create_passthrough(struct xrt_compositor *xc, const struct xrt_passthrough_create_info *info)
{
	return xrt_comp_create_passthrough(to_native_compositor(xc), info);
}

static xrt_result_t
client_metal_compositor_create_passthrough_layer(struct xrt_compositor *xc,
                                                 const struct xrt_passthrough_layer_create_info *info)
{
	return xrt_comp_create_passthrough_layer(to_native_compositor(xc), info);
}

static xrt_result_t
client_metal_compositor_destroy_passthrough(struct xrt_compositor *xc)
{
	return xrt_comp_destroy_passthrough(to_native_compositor(xc));
}

static xrt_result_t
client_metal_compositor_set_thread_hint(struct xrt_compositor *xc, enum xrt_thread_hint hint, uint32_t thread_id)
{
	return xrt_comp_set_thread_hint(to_native_compositor(xc), hint, thread_id);
}

static void
client_metal_compositor_destroy(struct xrt_compositor *xc)
{
	struct client_metal_compositor *c = client_metal_compositor(xc);
	client_metal_release_trace_close(c);
	[c->command_queue release];
	free(c);
}

bool
client_metal_compositor_has_texture_provider(struct xrt_compositor_metal *compositor)
{
	return compositor && compositor->base.create_swapchain != client_metal_compositor_create_swapchain;
}

struct xrt_compositor_metal *
client_metal_compositor_create(struct xrt_compositor_native *xcn, void *metal_device, void *command_queue)
{
	if (xcn == NULL || metal_device == NULL || command_queue == NULL) {
		return NULL;
	}

	struct client_metal_compositor *c = calloc(1, sizeof(*c));
	if (c == NULL) {
		return NULL;
	}

	c->xcn = xcn;
	c->device = (__bridge id<MTLDevice>)metal_device;
	c->command_queue = [(__bridge id<MTLCommandQueue>)command_queue retain];
	client_metal_release_trace_open(c);

	c->base.base.get_swapchain_create_properties = client_metal_compositor_get_swapchain_create_properties;
	c->base.base.create_swapchain = client_metal_compositor_create_swapchain;
	c->base.base.import_swapchain = client_metal_compositor_import_swapchain;
	c->base.base.import_fence = client_metal_compositor_import_fence;
	c->base.base.create_semaphore = client_metal_compositor_create_semaphore;
	c->base.base.create_passthrough = client_metal_compositor_create_passthrough;
	c->base.base.create_passthrough_layer = client_metal_compositor_create_passthrough_layer;
	c->base.base.destroy_passthrough = client_metal_compositor_destroy_passthrough;
	c->base.base.begin_session = client_metal_compositor_begin_session;
	c->base.base.end_session = client_metal_compositor_end_session;
	c->base.base.predict_frame = client_metal_compositor_predict_frame;
	c->base.base.mark_frame = client_metal_compositor_mark_frame;
	c->base.base.wait_frame = client_metal_compositor_wait_frame;
	c->base.base.begin_frame = client_metal_compositor_begin_frame;
	c->base.base.discard_frame = client_metal_compositor_discard_frame;
	c->base.base.layer_begin = client_metal_compositor_layer_begin;
	c->base.base.layer_projection = client_metal_compositor_layer_projection;
	c->base.base.layer_projection_depth = client_metal_compositor_layer_projection_depth;
	c->base.base.layer_quad = client_metal_compositor_layer_quad;
	c->base.base.layer_cube = client_metal_compositor_layer_cube;
	c->base.base.layer_cylinder = client_metal_compositor_layer_cylinder;
	c->base.base.layer_equirect1 = client_metal_compositor_layer_equirect1;
	c->base.base.layer_equirect2 = client_metal_compositor_layer_equirect2;
	c->base.base.layer_passthrough = client_metal_compositor_layer_passthrough;
	c->base.base.layer_commit = client_metal_compositor_layer_commit;
	c->base.base.layer_commit_with_semaphore = client_metal_compositor_layer_commit_with_semaphore;
	c->base.base.get_display_refresh_rate = client_metal_compositor_get_display_refresh_rate;
	c->base.base.request_display_refresh_rate = client_metal_compositor_request_display_refresh_rate;
	c->base.base.set_performance_level = client_metal_compositor_set_performance_level;
	c->base.base.get_reference_bounds_rect = client_metal_compositor_get_reference_bounds_rect;
	c->base.base.destroy = client_metal_compositor_destroy;
	c->base.base.set_thread_hint = client_metal_compositor_set_thread_hint;
	c->base.base.info.max_texture_size = xcn->base.info.max_texture_size;

	bool has_fp16 = false;
	for (uint32_t i = 0; i < xcn->base.info.format_count; i++) {
		has_fp16 = has_fp16 || xcn->base.info.formats[i] == 97; // VK_FORMAT_R16G16B16A16_SFLOAT
		int64_t format = vk_format_to_metal((uint32_t)xcn->base.info.formats[i]);
		if (format == 0) {
			continue;
		}

		c->base.base.info.formats[c->base.base.info.format_count++] = format;
	}

	// Last, so apps that take the first format keep their current 8-bit one.
	if (has_fp16 && debug_get_bool_option_macos_10bit()) {
		c->base.base.info.formats[c->base.base.info.format_count++] = MTLPixelFormatRGBA16Float;
	}

	if (c->base.base.info.format_count == 0) {
		client_metal_compositor_destroy(&c->base.base);
		return NULL;
	}

	return &c->base;
}
