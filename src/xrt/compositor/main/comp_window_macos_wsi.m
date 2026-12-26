// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief macOS Metal surface with generic Vulkan swapchain presentation and pacing.
 * @ingroup comp_main
 */
#import <CoreVideo/CoreVideo.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#import <QuartzCore/QuartzCore.h>

#include "main/comp_window.h"
#include "main/comp_macos_presenter.h"
#include "main/comp_window_macos_hosted.h"
#include "util/u_macos_hosted_client.h"
#include "util/comp_metal_gpu_priority.h"
#include <math.h>
#include <string.h>
#include "main/comp_macos_frontend.h"
#include "main/comp_vulkan_passthrough.h"
#include "render/render_output.h"
#include "main/comp_macos_display.h"
#include "main/comp_macos_display_timing.h"
#include "main/comp_present_feedback_correction.h"
#include "main/comp_latency_drain.h"
#include "main/comp_present_wait_delay.h"
#include "util/u_debug.h"
#include "util/u_misc.h"
#include "util/u_play_area.h"
#include "math/m_api.h"
#include "math/m_vec3.h"
#include "util/u_pacing.h"
#include "util/u_timing_trace.h"
#include "util/u_time.h"
#include "os/os_time.h"
#include <inttypes.h>
#include <stdio.h>

DEBUG_GET_ONCE_NUM_OPTION(macos_generic_refresh, "XRT_MACOS_REFRESH_RATE_HZ", 0)
DEBUG_GET_ONCE_NUM_OPTION(macos_wsi_image_count, "XRT_COMPOSITOR_PREFERRED_IMAGE_COUNT", 3)

DEBUG_GET_ONCE_BOOL_OPTION(macos_wsi_passthrough, "XRT_MACOS_WSI_PASSTHROUGH", false)
DEBUG_GET_ONCE_BOOL_OPTION(macos_system_passthrough, "XRT_MACOS_SYSTEM_PASSTHROUGH", false)
DEBUG_GET_ONCE_BOOL_OPTION(macos_play_area, "XRT_MACOS_PLAY_AREA", false)

/*
 * Opt-in: when frames keep reaching the display a refresh later than usual,
 * skip one refresh to drain the extra queued frame. Needs present-wait.
 */
DEBUG_GET_ONCE_BOOL_OPTION(macos_wsi_latency_drain, "XRT_MACOS_WSI_LATENCY_DRAIN", false)
DEBUG_GET_ONCE_NUM_OPTION(macos_wsi_latency_drain_sustain_ms, "XRT_MACOS_WSI_LATENCY_DRAIN_SUSTAIN_MS", 500)
DEBUG_GET_ONCE_NUM_OPTION(macos_wsi_latency_drain_cooldown_ms, "XRT_MACOS_WSI_LATENCY_DRAIN_COOLDOWN_MS", 1000)

/*
 * Opt-in: without VK_GOOGLE_display_timing, measure the present-to-display
 * delay with non-blocking present-waits on recent frames and feed it to the
 * pacer, so predicted display times (and so poses) match the real display.
 */
DEBUG_GET_ONCE_BOOL_OPTION(macos_wsi_present_wait_calibration, "XRT_MACOS_WSI_PRESENT_WAIT_CALIBRATION", false)

/*
 * Presents between the frame being presented and the one checked. Frames
 * normally reach the display about 2 refreshes after their desired time, so by
 * the next present the frame 3 presents back has been shown for most of a
 * refresh; one refresh later than that and it has not.
 */
#define WSI_LATENCY_DRAIN_LOOKBACK 3

//! Recent frames checked after each present, newest first.
#define WSI_PRESENT_WAIT_LOOKBACK 4


// Keep the validated CV source opt-in while comparing Apple's replacement APIs.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
DEBUG_GET_ONCE_NUM_OPTION(macos_generic_latch_us, "XRT_MACOS_WSI_GENERIC_LATCH_US", 0)

#define WSI_TIMING_HISTORY 2048

struct comp_window_macos_wsi
{
	struct comp_target_swapchain base;
	struct comp_macos_frontend *frontend;
	struct u_macos_hosted_client *hosted_client;
	atomic_bool display_lost;
	atomic_bool display_active;
	atomic_bool mode_dirty;
	bool reconfig_cb_registered;
	bool passthrough_warning;
	bool system_view_session_active;
	bool button_view_requested;
	bool play_area_enabled;
	bool play_area_had_tracking;
	bool play_area_drawn;
	int64_t play_area_last_tracking_ns;
	int64_t play_area_last_draw_ns;
	struct xrt_vec3 play_area_last_position;
	bool system_view_requested;
	bool system_view_visible;
	uint64_t system_view_toggle_count;
	float physical_rate_hz;
	int64_t last_mode_poll_ns;
	struct comp_macos_frontend_info frontend_info;

	struct comp_macos_display_link *display_link;
	mach_timebase_info_data_t timebase;
	atomic_uint_fast64_t latest_vblank_ns;
	int64_t period_ns;
	bool use_cv, calibrate;

	//! Corrects feedback for the adaptive display-timing pacer, without CVDisplayLink.
	bool adaptive;
	struct comp_present_feedback_correction correction;
	int64_t base_present_offset_ns;
	int64_t applied_delay_ns;
	struct comp_vulkan_passthrough *passthrough;
	struct render_output *output;
	struct comp_target_image *swapchain_images;
	VkImageUsageFlags surface_image_usage;
	uint64_t last_vblank_ns;
	int64_t calibrated_offset_ns;
	uint32_t offset_samples;
	struct
	{
		int64_t id, desired_ns, gpu_end_ns;
		uint64_t ticket;
		bool valid, has_gpu_end;
	} history[WSI_TIMING_HISTORY];

	bool drain_enabled;
	struct comp_latency_drain drain;
	bool wait_calibration;

	// Experiment instrumentation; never write files from the display-link callback.
	struct comp_target ops;
	FILE *feedback, *acquire, *gpu, *refresh, *vblank, *offset, *adaptive_trace, *drain_trace;
};

static struct comp_window_macos_wsi *
from_target(struct comp_target *ct)
{
	return (struct comp_window_macos_wsi *)ct;
}

// Mirror the native target's host-clock conversion and output-phase projection.
// Only publish a timestamp here: the compositor thread owns the pacer and traces.
static void
cv_tick(void *context, uint64_t now_host_ns, uint64_t output_host_ns, bool now_is_vblank)
{
	struct comp_window_macos_wsi *w = context;
	if (now_host_ns == 0 || output_host_ns == 0 || w->period_ns <= 0) {
		return;
	}
	int64_t before_ns = os_monotonic_get_ns();
	uint64_t host_ns = (uint64_t)(((__uint128_t)CVGetCurrentHostTime() * w->timebase.numer) / w->timebase.denom);
	int64_t after_ns = os_monotonic_get_ns();
	int64_t offset_ns = before_ns + (after_ns - before_ns) / 2 - (int64_t)host_ns;
	int64_t now_ns = (int64_t)now_host_ns + offset_ns;
	int64_t output_ns = (int64_t)output_host_ns + offset_ns;
	if (now_ns <= 0 || output_ns <= 0) {
		return;
	}
	// CADisplayLink's timestamp is the previous refresh; projecting its target back
	// with a rounded period could land one refresh early.
	uint64_t vblank_ns =
	    now_is_vblank ? (uint64_t)now_ns
	                  : comp_macos_last_vblank_ns((uint64_t)output_ns, (uint64_t)now_ns, (uint64_t)w->period_ns);
	if (vblank_ns > 0) {
		atomic_store_explicit(&w->latest_vblank_ns, vblank_ns, memory_order_release);
	}
}

static VkResult
update_timings(struct comp_target *ct)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	if (w->display_lost) {
		return VK_ERROR_OUT_OF_DATE_KHR;
	}
	// Preserve generic feedback delivery, including the optional calibration observer.
	VkResult ret = w->ops.update_timings(ct);
	uint64_t vblank_ns = atomic_exchange_explicit(&w->latest_vblank_ns, 0, memory_order_acquire);
	if (vblank_ns != 0 && vblank_ns > w->last_vblank_ns && w->base.upc != NULL) {
		u_pc_update_vblank_from_display_control(w->base.upc, (int64_t)vblank_ns);
		if (w->vblank != NULL) {
			fprintf(w->vblank, "%llu,%llu,%" PRIi64 "\n", (unsigned long long)os_monotonic_get_ns(),
			        (unsigned long long)vblank_ns, w->period_ns);
		}
		w->last_vblank_ns = vblank_ns;
	}
	return ret;
}

static xrt_result_t
get_rates(struct comp_target *ct, uint32_t *count, float *rates)
{
	*count =
	    comp_macos_display_rates(from_target(ct)->frontend_info.display_id, XRT_MAX_SUPPORTED_REFRESH_RATES, rates);
	return *count > 0 ? XRT_SUCCESS : XRT_ERROR_OUTPUT_REQUEST_FAILURE;
}

static xrt_result_t
get_rate(struct comp_target *ct, float *rate)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	CGDirectDisplayID display = w->frontend_info.display_id;
	CGDisplayModeRef mode = CGDisplayIsActive(display) ? CGDisplayCopyDisplayMode(display) : NULL;
	if (mode == NULL) {
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}
	// A desktop window is smaller than its display; only a headset fills it.
	bool windowed = w->frontend != NULL && comp_macos_frontend_is_desktop(w->frontend);
	if (!windowed && (CGDisplayModeGetPixelWidth(mode) != w->frontend_info.pixel_width ||
	                  CGDisplayModeGetPixelHeight(mode) != w->frontend_info.pixel_height)) {
		CGDisplayModeRelease(mode);
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}
	*rate = (float)CGDisplayModeGetRefreshRate(mode);
	CGDisplayModeRelease(mode);
	return *rate > 0 ? XRT_SUCCESS : XRT_ERROR_OUTPUT_REQUEST_FAILURE;
}

/*
 * Called at initialization, and by the compositor between frames or while no
 * session runs (see comp_refresh_request), so the pacer and display link are idle.
 */
static xrt_result_t
apply_refresh(struct comp_target *ct, float hz)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	float selected_hz = 0, current_hz = 0;
	CGDirectDisplayID display = w->frontend_info.display_id;
	CGDisplayModeRef mode = comp_macos_display_copy_mode(display, hz, &selected_hz);
	if (mode == NULL) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}
	(void)get_rate(ct, &current_hz);
	if (fabsf(current_hz - selected_hz) < 0.05f && fabsf(w->physical_rate_hz - selected_hz) < 0.05f) {
		CGDisplayModeRelease(mode);
		return XRT_SUCCESS;
	}
	struct vk_bundle *vk = &ct->c->base.vk;
	if (w->base.swapchain.handle != VK_NULL_HANDLE) {
		if (vk->vkDeviceWaitIdle(vk->device) != VK_SUCCESS) {
			CGDisplayModeRelease(mode);
			return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
		}
		(void)w->ops.update_timings(ct);
	}
	bool restart = comp_macos_display_link_running(w->display_link);
	comp_macos_display_link_destroy(&w->display_link);
	bool result = fabsf(current_hz - selected_hz) < 0.05f || comp_macos_display_set_mode(display, mode);
	CGDisplayModeRelease(mode);
	if (!result) {
		COMP_ERROR(ct->c, "WSI physical mode did not settle at %.3f Hz", selected_hz);
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}
	float actual_hz = 0;
	if (get_rate(ct, &actual_hz) != XRT_SUCCESS) {
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}
	w->physical_rate_hz = actual_hz;
	w->period_ns = (int64_t)llround(1e9 / actual_hz);
	if (w->use_cv) {
		w->display_link = comp_macos_display_link_create(display, cv_tick, w);
		if (w->display_link == NULL || comp_macos_display_link_period(w->display_link) <= 0) {
			w->display_lost = true;
			return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
		}
		w->period_ns = comp_macos_display_link_period(w->display_link);
	}
	atomic_store_explicit(&w->latest_vblank_ns, 0, memory_order_release);
	w->last_vblank_ns = 0;
	w->offset_samples = 0;
	w->calibrated_offset_ns = 0;
	memset(w->history, 0, sizeof(w->history));
	comp_present_feedback_correction_reset(&w->correction, w->period_ns);
	if (w->adaptive && w->applied_delay_ns != 0 && w->base.upc != NULL) {
		u_pc_update_present_offset(w->base.upc, 0, w->base_present_offset_ns);
	}
	w->applied_delay_ns = 0;
	ct->c->frame_interval_ns = (uint64_t)w->period_ns;
	if (w->base.upc != NULL && !u_pc_update_frame_period(w->base.upc, w->period_ns)) {
		w->display_lost = true;
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}
	if (restart && w->display_link != NULL && !comp_macos_display_link_start(w->display_link)) {
		w->display_lost = true;
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}
	COMP_INFO(ct->c, "WSI physical refresh %.3f -> %.3f Hz; pacing IDs preserved", current_hz, actual_hz);
	return XRT_SUCCESS;
}

static xrt_result_t
request_rate(struct comp_target *ct, float hz)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	if (!isfinite(hz) || hz <= 0) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}
	// Unsupported requests change nothing.
	float selected;
	CGDisplayModeRef mode = comp_macos_display_copy_mode(w->frontend_info.display_id, hz, &selected);
	if (mode == NULL) {
		return XRT_ERROR_INVALID_ARGUMENT;
	}
	CGDisplayModeRelease(mode);
	return apply_refresh(ct, hz);
}

static void
display_reconfig_cb(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *user_info)
{
	struct comp_window_macos_wsi *w = user_info;
	if (w == NULL || (flags & kCGDisplayBeginConfigurationFlag) != 0) {
		return;
	}
	if (display != w->frontend_info.display_id) {
		return;
	}
	if ((flags & (kCGDisplayRemoveFlag | kCGDisplayDisabledFlag)) != 0) {
		atomic_store_explicit(&w->display_active, false, memory_order_release);
		return;
	}
	atomic_store_explicit(&w->display_active, CGDisplayIsActive(display), memory_order_release);
	if ((flags & kCGDisplaySetModeFlag) != 0) {
		atomic_store_explicit(&w->mode_dirty, true, memory_order_release);
	}
}

static void
allocate_frame(struct comp_target *ct, int64_t *out_frame_id)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	// Follow a mode change made outside Monado (e.g. System Settings) via the
	// CoreGraphics reconfiguration callback, avoiding per-frame WindowServer IPC.
	bool check_mode = atomic_exchange_explicit(&w->mode_dirty, false, memory_order_acq_rel);
	if (!check_mode && !w->reconfig_cb_registered) {
		int64_t now = os_monotonic_get_ns();
		if (now - w->last_mode_poll_ns > 500000000) {
			w->last_mode_poll_ns = now;
			check_mode = true;
		}
	}
	if (!atomic_load_explicit(&w->display_lost, memory_order_acquire) && check_mode) {
		bool active = CGDisplayIsActive(w->frontend_info.display_id);
		atomic_store_explicit(&w->display_active, active, memory_order_release);
		float physical = 0;
		if (active && get_rate(ct, &physical) == XRT_SUCCESS && fabsf(physical - w->physical_rate_hz) > 0.05f) {
			if (apply_refresh(ct, physical) != XRT_SUCCESS) {
				atomic_store_explicit(&w->display_lost, true, memory_order_release);
			}
		}
	}
	w->ops.allocate_frame(ct, out_frame_id);
}

static bool
check_ready(struct comp_target *ct)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	bool active = w->reconfig_cb_registered ? atomic_load_explicit(&w->display_active, memory_order_acquire)
	                                        : CGDisplayIsActive(w->frontend_info.display_id);
	if (atomic_load_explicit(&w->display_lost, memory_order_acquire) || !active) {
		if (!atomic_load_explicit(&w->display_lost, memory_order_acquire)) {
			COMP_ERROR(
			    ct->c,
			    "WSI display %u is inactive (online=%d, main=%u); restart the target after reconnecting",
			    w->frontend_info.display_id, CGDisplayIsOnline(w->frontend_info.display_id),
			    CGMainDisplayID());
			atomic_store_explicit(&w->display_lost, true, memory_order_release);
		}
		return false;
	}
	return w->ops.check_ready(ct);
}

/*
 * Idle display sleep also sleeps the headset's display, and an asleep display
 * cannot change mode or present. When an application starts while the Mac's
 * displays are asleep, wake them as user activity does.
 */
static bool
wake_display(struct comp_target *ct, CGDirectDisplayID display)
{
	if (CGDisplayIsActive(display) && !CGDisplayIsAsleep(display)) {
		return true;
	}
	IOPMAssertionID activity = kIOPMNullAssertionID;
	IOReturn ret =
	    IOPMAssertionDeclareUserActivity(CFSTR("Monado: XR application starting"), kIOPMUserActiveLocal, &activity);
	if (ret != kIOReturnSuccess) {
		COMP_ERROR(ct->c, "Headset display %u is asleep and could not be woken (0x%x)", display, ret);
		return false;
	}
	COMP_WARN(ct->c, "Headset display %u was asleep; waking it", display);
	bool awake = false;
	int64_t deadline = os_monotonic_get_ns() + 5 * (int64_t)U_TIME_1S_IN_NS;
	while (!awake && os_monotonic_get_ns() < deadline) {
		awake = CGDisplayIsActive(display) && !CGDisplayIsAsleep(display);
		if (!awake) {
			os_nanosleep(50 * U_TIME_1MS_IN_NS);
		}
	}
	IOPMAssertionRelease(activity);
	if (!awake) {
		COMP_ERROR(ct->c, "Headset display %u did not wake within 5 s", display);
	}
	return awake;
}

static bool
init_window(struct comp_target *ct)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	w->frontend = comp_macos_frontend_create(ct->c, w->hosted_client, &w->frontend_info);
	if (w->frontend == NULL) {
		return false;
	}
	if (!wake_display(ct, w->frontend_info.display_id)) {
		return false;
	}
	atomic_store_explicit(&w->display_active, CGDisplayIsActive(w->frontend_info.display_id), memory_order_release);
	atomic_store_explicit(&w->mode_dirty, false, memory_order_release);
	if (!w->reconfig_cb_registered &&
	    CGDisplayRegisterReconfigurationCallback(display_reconfig_cb, w) == kCGErrorSuccess) {
		w->reconfig_cb_registered = true;
	}
	CAMetalLayer *layer = w->frontend_info.metal_layer;
	id<MTLDevice> device = MTLCreateSystemDefaultDevice();
	if (device == nil) {
		return false;
	}
	layer.device = device;
	[device release];
	layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
	layer.framebufferOnly = NO;
	layer.displaySyncEnabled = YES;
	layer.maximumDrawableCount = 3;
	layer.drawableSize = CGSizeMake(w->frontend_info.pixel_width, w->frontend_info.pixel_height);
	CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	layer.colorspace = color;
	CGColorSpaceRelease(color);
	w->base.override.compositor_extent = true;
	w->base.override.extent = (VkExtent2D){w->frontend_info.pixel_width, w->frontend_info.pixel_height};
	CGDisplayModeRef mode = CGDisplayCopyDisplayMode(w->frontend_info.display_id);
	double hz = mode != NULL ? CGDisplayModeGetRefreshRate(mode) : 0;
	if (mode != NULL) {
		CGDisplayModeRelease(mode);
	}
	if (hz <= 0) {
		COMP_ERROR(ct->c, "Generic WSI requires a display mode with a known refresh rate");
		return false;
	}
	w->physical_rate_hz = (float)hz;
	ct->c->frame_interval_ns = (uint64_t)(1e9 / hz);
	w->period_ns = (int64_t)ct->c->frame_interval_ns;
	if (w->use_cv) {
		mach_timebase_info(&w->timebase);
		w->display_link = comp_macos_display_link_create(w->frontend_info.display_id, cv_tick, w);
		w->period_ns = comp_macos_display_link_period(w->display_link);
		if (w->display_link == NULL || w->period_ns <= 0) {
			COMP_ERROR(ct->c, "Could not initialize generic WSI CVDisplayLink with a valid period");
			return false;
		}
		ct->c->frame_interval_ns = (uint64_t)w->period_ns;
	}
	comp_present_feedback_correction_reset(&w->correction, w->period_ns);
	// GOOGLE display timing needs no conversion: MoltenVK reports Mach absolute time,
	// the same CLOCK_UPTIME_RAW domain as os_monotonic_get_ns() on macOS.
	int requested_hz = debug_get_num_option_macos_generic_refresh();
	if (requested_hz > 0 && apply_refresh(ct, (float)requested_hz) != XRT_SUCCESS) {
		COMP_ERROR(ct->c, "Could not apply WSI startup refresh %d Hz", requested_hz);
		return false;
	}
	comp_macos_frontend_show(w->frontend);
	return true;
}

static bool
init_surface(struct comp_target *ct, uint32_t width, uint32_t height)
{
	(void)width;
	(void)height;
	struct comp_window_macos_wsi *w = from_target(ct);
	struct vk_bundle *vk = &ct->c->base.vk;
	if (!vk->has_GOOGLE_display_timing) {
		if (w->hosted_client != NULL || w->adaptive) {
			COMP_ERROR(
			    ct->c,
			    "Hosted or adaptive WSI requires presentation feedback; GOOGLE display timing unavailable");
			return false;
		}
		w->calibrate = false;
		COMP_WARN(
		    ct->c,
		    "WSI presentation feedback unavailable: retaining CVDisplayLink pacing without offset calibration");
	}
	// Same XRT_MACOS_GPU_QUEUE_PRIORITY handling as the native target; MoltenVK presents on this queue.
	comp_metal_gpu_priority_apply(vk, NULL);
	VkMetalSurfaceCreateInfoEXT info = {
	    .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
	    .pLayer = w->frontend_info.metal_layer,
	};
	return vk->vkCreateMetalSurfaceEXT(vk->instance, &info, NULL, &w->base.surface.handle) == VK_SUCCESS;
}

static void
flush_window(struct comp_target *ct)
{
	(void)ct;
	[CATransaction flush];
}

static void
set_title(struct comp_target *ct, const char *title)
{
	comp_macos_frontend_set_title(from_target(ct)->frontend, title);
}

static bool
destroy_output(struct comp_window_macos_wsi *w)
{
	struct comp_target *ct = &w->base.base;
	VkResult ret = render_output_destroy(&w->output);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "WSI output drain failed (%d); retaining private images and swapchain", ret);
		w->display_lost = true;
		return false;
	}
	if (w->swapchain_images != NULL) {
		free(ct->images); // Views/images themselves belong to render_output.
		ct->images = w->swapchain_images;
		w->swapchain_images = NULL;
		ct->image_usage = w->surface_image_usage;
		ct->final_layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	}
	return true;
}

static void
destroy(struct comp_target *ct)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	if (w->reconfig_cb_registered) {
		CGDisplayRemoveReconfigurationCallback(display_reconfig_cb, w);
		w->reconfig_cb_registered = false;
	}
	if (w->display_link != NULL) {
		comp_macos_display_link_destroy(&w->display_link);
	}
	if (!comp_vulkan_passthrough_destroy(&w->passthrough)) {
		w->display_lost = true;
		return;
	}
	if (!destroy_output(w)) {
		return;
	}
	comp_target_swapchain_cleanup(&w->base);
	comp_macos_frontend_destroy(&w->frontend);
	u_macos_hosted_client_release(w->hosted_client);

	FILE *files[] = {w->feedback, w->acquire,        w->gpu,        w->refresh, w->vblank,
	                 w->offset,   w->adaptive_trace, w->drain_trace};
	for (uint32_t i = 0; i < ARRAY_SIZE(files); ++i) {
		if (files[i] != NULL) {
			fclose(files[i]);
		}
	}
	free(w);
}

// Called for each feedback entry before the generic helper delivers it to the pacer.
static void
trace_feedback(struct comp_target_swapchain *cts, VkPastPresentationTimingGOOGLE *t)
{
	struct comp_window_macos_wsi *w = (struct comp_window_macos_wsi *)cts;
	// Trace what the driver reported, before any correction.
	if (w->feedback != NULL) {
		fprintf(w->feedback, "feedback,%u,%llu,%llu,%llu,0,0,0,0,0,%llu,%llu,0\n", t->presentID,
		        (unsigned long long)os_monotonic_get_ns(), (unsigned long long)t->desiredPresentTime,
		        (unsigned long long)t->actualPresentTime, (unsigned long long)t->earliestPresentTime,
		        (unsigned long long)t->presentMargin);
	}
	uint32_t slot = t->presentID % WSI_TIMING_HISTORY;
	bool known = w->history[slot].valid && w->history[slot].id == t->presentID;
	if (known && t->actualPresentTime > 0) {
		int64_t sample_ns = (int64_t)t->actualPresentTime - w->history[slot].desired_ns;
		comp_macos_frontend_note_presented(w->frontend, w->history[slot].ticket);
		bool accepted = w->calibrate && sample_ns > 0 && sample_ns <= w->period_ns * 4;
		if (accepted) {
			w->calibrated_offset_ns =
			    w->offset_samples == 0 ? sample_ns : (w->calibrated_offset_ns * 7 + sample_ns) / 8;
			if (w->offset_samples < UINT32_MAX) {
				w->offset_samples++;
			}
			if (w->offset_samples >= 8) {
				u_pc_update_present_offset(cts->upc, t->presentID, w->calibrated_offset_ns);
			}
		}
		if (w->offset != NULL) {
			fprintf(w->offset, "%u,%" PRIi64 ",%" PRIi64 ",%u,%d\n", t->presentID, sample_ns,
			        w->calibrated_offset_ns, w->offset_samples, accepted);
		}
	}
	if (w->adaptive && known) {
		int64_t desired_ns = w->history[slot].desired_ns;
		if (t->actualPresentTime > 0) {
			comp_present_feedback_correction_observe(&w->correction, desired_ns,
			                                         (int64_t)t->actualPresentTime);
		}
		uint64_t raw_margin = t->presentMargin;
		comp_present_feedback_correction_apply(&w->correction, desired_ns, w->history[slot].has_gpu_end,
		                                       w->history[slot].gpu_end_ns, &t->actualPresentTime,
		                                       &t->earliestPresentTime, &t->presentMargin);
		// Predicted display times must include the delay removed from the feedback.
		int64_t delay_ns = w->correction.delay_ns;
		if (llabs(delay_ns - w->applied_delay_ns) > 100000 && cts->upc != NULL) {
			u_pc_update_present_offset(cts->upc, t->presentID, w->base_present_offset_ns + delay_ns);
			w->applied_delay_ns = delay_ns;
		}
		if (w->adaptive_trace != NULL) {
			fprintf(w->adaptive_trace, "%u,%" PRIi64 ",%llu,%llu,%d,%" PRIi64 ",%llu\n", t->presentID,
			        delay_ns, (unsigned long long)raw_margin, (unsigned long long)t->presentMargin,
			        w->history[slot].has_gpu_end, w->history[slot].gpu_end_ns,
			        (unsigned long long)t->actualPresentTime);
		}
	}
	if (known) {
		w->history[slot].valid = false;
	}
}

static FILE *
open_trace(const char *name, const char *header);

static void
present_wait_calibration_setup(struct comp_window_macos_wsi *w)
{
	if (!debug_get_bool_option_macos_wsi_present_wait_calibration() || w->wait_calibration) {
		return;
	}
	if (w->calibrate || w->adaptive) {
		COMP_WARN(w->base.base.c, "WSI present-wait calibration not needed: display timing feedback is in use");
		return;
	}
#ifdef VK_KHR_present_wait2
	if (w->base.surface.present_wait2_supported) {
		w->wait_calibration = true;
		w->offset_samples = 0;
		if (w->offset == NULL) {
			w->offset = open_trace("cv_offset", "frame_id,sample_ns,filtered_ns,sample_count,accepted");
		}
		COMP_WARN(w->base.base.c, "WSI present-wait calibration on");
		return;
	}
#endif
	COMP_WARN(w->base.base.c, "WSI present-wait calibration requested, but present-wait is unavailable");
}

static void
latency_drain_setup(struct comp_window_macos_wsi *w)
{
	present_wait_calibration_setup(w);
	if (!debug_get_bool_option_macos_wsi_latency_drain() || w->drain_enabled) {
		return;
	}
#ifdef VK_KHR_present_wait2
	if (w->base.surface.present_wait2_supported) {
		int64_t sustain_ms = debug_get_num_option_macos_wsi_latency_drain_sustain_ms();
		int64_t cooldown_ms = debug_get_num_option_macos_wsi_latency_drain_cooldown_ms();
		sustain_ms = sustain_ms < 0 ? 0 : sustain_ms;
		cooldown_ms = cooldown_ms < 0 ? 0 : cooldown_ms;
		comp_latency_drain_init(&w->drain, sustain_ms * U_TIME_1MS_IN_NS, cooldown_ms * U_TIME_1MS_IN_NS);
		w->drain_enabled = true;
		w->drain_trace = open_trace("latency_drain", "frame_id,event_ns,backlog_ns,skip_ns,drains");
		COMP_WARN(w->base.base.c, "WSI latency drain on: sustain %" PRIi64 " ms, cooldown %" PRIi64 " ms",
		          sustain_ms, cooldown_ms);
		return;
	}
#endif
	COMP_WARN(w->base.base.c, "WSI latency drain requested, but present-wait is unavailable; leaving it off");
}

static void
create_images(struct comp_target *ct, const struct comp_target_create_images_info *info, struct vk_bundle_queue *queue)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	struct comp_target_create_images_info fifo = *info;
	ct->passthrough_unsupported = true;
	ct->passthrough_requires_graphics_alpha = false;
	if (w->system_view_requested) {
		comp_macos_frontend_set_system_view(w->frontend, COMP_MACOS_SYSTEM_VIEW_PREPARING);
		w->system_view_visible = false;
	}
	if (!comp_vulkan_passthrough_destroy(&w->passthrough)) {
		w->display_lost = true;
		return;
	}
	if (!destroy_output(w)) {
		return;
	}
	bool camera_enabled = debug_get_bool_option_macos_wsi_passthrough();
	bool private_output = ct->c->settings.use_compute || camera_enabled;
	if (private_output) {
		// Keep shader writes and the camera's application texture off the
		// Metal drawable. The final fragment pass writes the drawable.
		fifo.image_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	}
	fifo.present_mode = VK_PRESENT_MODE_FIFO_KHR;
	// MoltenVK sets the layer's drawable count from the Vulkan swapchain.
	fifo.preferred_image_count = debug_get_num_option_macos_wsi_image_count();
	w->ops.create_images(ct, &fifo, queue);
	if (w->base.swapchain.handle == VK_NULL_HANDLE) {
		return;
	}
	latency_drain_setup(w);
	if (private_output) {
		VkImageView destinations[XRT_MAX_SWAPCHAIN_IMAGES];
		if (ct->image_count > ARRAY_SIZE(destinations)) {
			w->display_lost = true;
			return;
		}
		for (uint32_t i = 0; i < ct->image_count; i++) {
			destinations[i] = ct->images[i].view;
		}
		VkImageUsageFlags usage = info->image_usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		w->output =
		    render_output_create(&ct->c->base.vk, queue, ct->c->shaders.fullscreen_vert,
		                         ct->c->shaders.output_frag, ct->format, (VkExtent2D){ct->width, ct->height},
		                         usage, destinations, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, ct->image_count);
		struct comp_target_image *images = U_TYPED_ARRAY_CALLOC(struct comp_target_image, ct->image_count);
		if (w->output == NULL || images == NULL) {
			free(images);
			COMP_ERROR(ct->c, "Could not create private WSI output");
			w->display_lost = true;
			return;
		}
		w->swapchain_images = ct->images;
		w->surface_image_usage = ct->image_usage;
		ct->images = images;
		ct->image_usage = usage;
		ct->final_layout = VK_IMAGE_LAYOUT_GENERAL;
		for (uint32_t i = 0; i < ct->image_count; i++) {
			images[i].handle = render_output_image(w->output, i);
			images[i].view = render_output_view(w->output, i);
			if (ct->c->settings.use_compute) {
				images[i].storage_view = images[i].view;
			}
		}
		COMP_INFO(ct->c, "WSI %s output: %u private images, fragment pass to presentation images",
		          ct->c->settings.use_compute ? "compute" : "graphics", ct->image_count);
	}
	if (w->display_link != NULL && !comp_macos_display_link_running(w->display_link)) {
		if (!comp_macos_display_link_start(w->display_link)) {
			COMP_ERROR(ct->c, "Could not start generic WSI CVDisplayLink");
			return;
		}
	}
	if (camera_enabled) {
		VkImageView destinations[XRT_MAX_SWAPCHAIN_IMAGES];
		for (uint32_t i = 0; i < ct->image_count; i++) {
			destinations[i] = w->swapchain_images[i].view;
		}
		w->passthrough = comp_vulkan_passthrough_create(ct, queue, w->hosted_client == NULL, destinations,
		                                                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
		ct->passthrough_unsupported = w->passthrough == NULL;
		ct->passthrough_requires_graphics_alpha = w->passthrough != NULL && !ct->c->settings.use_compute;
		if (w->play_area_enabled && w->passthrough != NULL) {
			u_play_area_enable();
		}
		if (w->passthrough == NULL) {
			COMP_ERROR(ct->c, "Could not initialize Vulkan camera composition");
		}
	} else {
		COMP_INFO(ct->c,
		          "PS VR2 passthrough is unsupported with the WSI presenter; use XRT_MACOS_PRESENTER=native "
		          "for passthrough sessions");
	}
	struct vk_bundle *vk = &ct->c->base.vk;
	VkRefreshCycleDurationGOOGLE duration = {0};
	PFN_vkGetRefreshCycleDurationGOOGLE get_refresh =
	    vk->has_GOOGLE_display_timing ? (PFN_vkGetRefreshCycleDurationGOOGLE)vk->vkGetDeviceProcAddr(
	                                        vk->device, "vkGetRefreshCycleDurationGOOGLE")
	                                  : NULL;
	VkResult ret = get_refresh != NULL ? get_refresh(vk->device, w->base.swapchain.handle, &duration)
	                                   : VK_ERROR_EXTENSION_NOT_PRESENT;
	if (ret == VK_SUCCESS && w->refresh != NULL) {
		fprintf(w->refresh, "%llu\n", (unsigned long long)duration.refreshDuration);
	}
	CAMetalLayer *layer = w->frontend_info.metal_layer;
	CFStringRef color = layer.colorspace != NULL ? CGColorSpaceCopyName(layer.colorspace) : NULL;
	COMP_INFO(
	    ct->c,
	    "EXPERIMENT generic WSI: CVDisplayLink=%d calibration=%d adaptive=%d, %u images, %ux%u, refresh=%llu ns",
	    w->use_cv, w->calibrate, w->adaptive, ct->image_count, ct->width, ct->height,
	    (unsigned long long)duration.refreshDuration);
	COMP_INFO(ct->c,
	          "EXPERIMENT effective layer: framebufferOnly=%d displaySync=%d transaction=%d drawables=%lu "
	          "timeout=%d format=%lu colorspace=%s",
	          layer.framebufferOnly, layer.displaySyncEnabled, layer.presentsWithTransaction,
	          (unsigned long)layer.maximumDrawableCount, layer.allowsNextDrawableTimeout,
	          (unsigned long)layer.pixelFormat, color != NULL ? [(NSString *)color UTF8String] : "none");
	if (color != NULL) {
		CFRelease(color);
	}
	// Properties that decide whether WindowServer can scan the layer out directly.
	COMP_INFO(ct->c,
	          "EXPERIMENT direct-display layer: opaque=%d edr=%d contentsScale=%.2f gravity=%s bounds=%.0fx%.0f "
	          "drawable=%.0fx%.0f hidden=%d opacity=%.2f sublayers=%lu superlayer=%d",
	          layer.opaque, layer.wantsExtendedDynamicRangeContent, layer.contentsScale,
	          [layer.contentsGravity UTF8String], layer.bounds.size.width, layer.bounds.size.height,
	          layer.drawableSize.width, layer.drawableSize.height, layer.hidden, layer.opacity,
	          (unsigned long)layer.sublayers.count, layer.superlayer != nil);
}

static bool
poll_play_area(struct comp_window_macos_wsi *w)
{
	if (!w->play_area_enabled || !u_play_area_enabled()) {
		return false;
	}
	struct u_play_area_view view;
	u_play_area_snapshot(&view);
	if (!view.editing && !view.confirmed && !view.scan_session_active) {
		w->play_area_had_tracking = false;
		goto hide;
	}
	struct xrt_device *head = w->base.base.c->xdev;
	struct xrt_space_relation pose = XRT_SPACE_RELATION_ZERO;
	struct xrt_pose eye_poses[2];
	struct xrt_fov unused[2];
	const struct xrt_vec3 eye_relation = {0.063f, 0, 0};
	const enum xrt_space_relation_flags tracked =
	    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_POSITION_VALID_BIT |
	    XRT_SPACE_RELATION_POSITION_TRACKED_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT;
	const int64_t now = os_monotonic_get_ns();
	const bool valid = xrt_device_get_view_poses(head, &eye_relation, now, XRT_VIEW_TYPE_STEREO, 2, &pose, unused,
	                                             eye_poses) == XRT_SUCCESS &&
	                   (pose.relation_flags & tracked) == tracked;
	const bool discontinuity = w->play_area_had_tracking &&
	                           now - w->play_area_last_tracking_ns < 100 * U_TIME_1MS_IN_NS &&
	                           m_vec3_len(m_vec3_sub(pose.pose.position, w->play_area_last_position)) > 0.75f;
	if (!valid || discontinuity || w->display_lost) {
		if (w->play_area_had_tracking || view.confirmed || w->display_lost) {
			u_play_area_invalidate();
			view.editing = false;
		}
		goto hide;
	}
	w->play_area_had_tracking = true;
	w->play_area_last_tracking_ns = now;
	w->play_area_last_position = pose.pose.position;
	if ((!view.editing && !view.confirmed) || (view.editing && !w->system_view_visible) ||
	    (!view.editing && u_play_area_distance(&view.polygon, (struct xrt_vec2){pose.pose.position.x,
	                                                                            pose.pose.position.z}) > 0.5f)) {
		goto hide;
	}
	// Core Animation handles the independent warning at the same rate for
	// service and hosted apps. Don't put this work on every game frame.
	if (w->play_area_drawn && now - w->play_area_last_draw_ns < 25 * U_TIME_1MS_IN_NS) {
		return view.editing;
	}
	w->play_area_last_draw_ns = now;
	for (uint32_t eye = 0; eye < 2; eye++) {
		struct xrt_pose resolved;
		math_pose_transform(&pose.pose, &eye_poses[eye], &resolved);
		eye_poses[eye] = resolved;
	}
	comp_macos_frontend_draw_play_area(w->frontend, &view, eye_poses, head->hmd->distortion.fov);
	w->play_area_drawn = true;
	return view.editing;

hide:
	if (w->play_area_drawn) {
		comp_macos_frontend_draw_play_area(w->frontend, NULL, NULL, NULL);
		w->play_area_drawn = false;
	}
	return view.editing;
}

static bool
poll_system_view(struct comp_target *ct, bool has_active_sessions)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	struct xrt_device *head = ct->c->xdev;
	const bool active = w->passthrough != NULL && !w->display_lost &&
	                    (has_active_sessions || comp_macos_frontend_has_active_host(w->frontend));
	if (debug_get_bool_option_macos_system_passthrough() && head->get_system_passthrough_toggle_count != NULL) {
		const uint64_t count = head->get_system_passthrough_toggle_count(head);
		if (!active || !w->system_view_session_active) {
			w->button_view_requested = false;
		} else if ((count - w->system_view_toggle_count) % 2 != 0) {
			w->button_view_requested = !w->button_view_requested;
		}
		w->system_view_toggle_count = count;
	}
	w->system_view_session_active = active;
	const bool editing = poll_play_area(w);
	const bool requested = w->passthrough != NULL && !w->display_lost && (w->button_view_requested || editing);

	if (requested != w->system_view_requested) {
		w->system_view_requested = requested;
		w->system_view_visible = false;
		comp_macos_frontend_set_system_view(w->frontend, requested ? COMP_MACOS_SYSTEM_VIEW_PREPARING
		                                                           : COMP_MACOS_SYSTEM_VIEW_OFF);
	}
	return requested;
}

static VkResult
acquire(struct comp_target *ct, uint32_t *index)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	if (w->display_lost) {
		return VK_ERROR_SURFACE_LOST_KHR;
	}
	uint64_t begin = os_monotonic_get_ns();
	VkResult ret = w->ops.acquire(ct, index);
	if (w->acquire != NULL) {
		fprintf(w->acquire, "%" PRIi64 ",%llu,%llu,%u,%d\n", w->base.current_frame_id,
		        (unsigned long long)begin, (unsigned long long)os_monotonic_get_ns(),
		        ret == VK_SUCCESS || ret == VK_SUBOPTIMAL_KHR ? *index : UINT32_MAX, ret);
	}
	return ret;
}

static void
present_wait_calibrate(struct comp_window_macos_wsi *w, int64_t now, const bool *shown)
{
	int64_t desired[WSI_PRESENT_WAIT_LOOKBACK];
	bool flags[WSI_PRESENT_WAIT_LOOKBACK];
	uint32_t count = 0;
	for (int64_t k = 1; k <= WSI_PRESENT_WAIT_LOOKBACK; k++) {
		int64_t id = w->base.current_frame_id - k;
		uint32_t slot = (uint64_t)id % WSI_TIMING_HISTORY;
		if (w->history[slot].id != id || w->history[slot].desired_ns <= 0) {
			continue;
		}
		desired[count] = w->history[slot].desired_ns;
		flags[count] = shown[k - 1];
		count++;
	}
	int64_t sample_ns = comp_present_wait_delay_estimate(now, w->period_ns, desired, flags, count);
	bool accepted = sample_ns > 0 && sample_ns <= w->period_ns * 4;
	if (accepted) {
		// Same filter as the display-timing calibration above.
		w->calibrated_offset_ns =
		    w->offset_samples == 0 ? sample_ns : (w->calibrated_offset_ns * 7 + sample_ns) / 8;
		if (w->offset_samples < UINT32_MAX) {
			w->offset_samples++;
		}
		if (w->offset_samples >= 8 && w->base.upc != NULL) {
			u_pc_update_present_offset(w->base.upc, w->base.current_frame_id, w->calibrated_offset_ns);
		}
	}
	if (w->offset != NULL) {
		fprintf(w->offset, "%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%u,%d\n", w->base.current_frame_id, sample_ns,
		        w->calibrated_offset_ns, w->offset_samples, accepted);
	}
}

static void
present_wait_check(struct comp_window_macos_wsi *w)
{
#ifdef VK_KHR_present_wait2
	if ((!w->drain_enabled && !w->wait_calibration) || w->base.current_frame_id <= WSI_PRESENT_WAIT_LOOKBACK) {
		return;
	}
	struct vk_bundle *vk = &w->base.base.c->base.vk;
	bool shown[WSI_PRESENT_WAIT_LOOKBACK];
	for (int64_t k = 1; k <= WSI_PRESENT_WAIT_LOOKBACK; k++) {
		VkPresentWait2InfoKHR info = {
		    .sType = VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR,
		    .presentId = (uint64_t)(w->base.current_frame_id - k),
		    .timeout = 0,
		};
		VkResult ret = vk->vkWaitForPresent2KHR(vk->device, w->base.swapchain.handle, &info);
		if (ret != VK_SUCCESS && ret != VK_TIMEOUT) {
			return;
		}
		shown[k - 1] = ret == VK_SUCCESS;
	}
	int64_t now = os_monotonic_get_ns();
	if (w->wait_calibration) {
		present_wait_calibrate(w, now, shown);
	}
	if (!w->drain_enabled) {
		return;
	}
	int64_t since = w->drain.backlog_since_ns;
	if (!comp_latency_drain_observe(&w->drain, now, !shown[WSI_LATENCY_DRAIN_LOOKBACK - 1])) {
		return;
	}
	int64_t period = w->period_ns > 0 ? w->period_ns : (int64_t)w->base.base.c->frame_interval_ns;
	// Holding the compositor for a refresh leaves one refresh without a new present.
	os_nanosleep(period);
	if (w->drain_trace != NULL) {
		fprintf(w->drain_trace, "%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%u\n",
		        w->base.current_frame_id, now, now - since, period, w->drain.drains);
	}
#else
	(void)w;
#endif
}

static VkResult
present(struct comp_target *ct,
        struct vk_bundle_queue *queue,
        uint32_t index,
        uint64_t value,
        int64_t desired,
        int64_t slop)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	{
		uint32_t slot = (uint64_t)w->base.current_frame_id % WSI_TIMING_HISTORY;
		w->history[slot].id = w->base.current_frame_id;
		w->history[slot].desired_ns = desired;
		w->history[slot].ticket = comp_macos_frontend_present_ticket(w->frontend);
		w->history[slot].has_gpu_end = false;
		w->history[slot].valid = true;
	}
	VkResult composed = VK_SUCCESS;
	bool camera_presented = false;
	const bool system_view = w->system_view_requested && w->passthrough != NULL;
	if (w->passthrough != NULL) {
		comp_vulkan_passthrough_set_active(w->passthrough, system_view || ct->c->passthrough_active);
	}
	if (system_view || ct->c->passthrough_active) {
		bool present_ready = true;
		if (w->passthrough == NULL) {
			if (!w->passthrough_warning) {
				COMP_WARN(ct->c,
				          "WSI passthrough unavailable; create must be rejected unless the bridge is "
				          "enabled");
				w->passthrough_warning = true;
			}
		} else {
			composed = comp_vulkan_passthrough_compose(
			    w->passthrough, index, !system_view && ct->c->passthrough_has_application_layers,
			    system_view, &present_ready);
			camera_presented = composed == VK_SUCCESS;
		}
		if (!present_ready) {
			// Do not acquire more images with uncertain layout/semaphore state.
			// Swapchain destruction on target teardown releases the acquired image.
			w->display_lost = true;
			if (system_view) {
				comp_macos_frontend_set_system_view(w->frontend, COMP_MACOS_SYSTEM_VIEW_OFF);
				w->system_view_visible = false;
			}
			return composed;
		}
	}
	if (system_view && !camera_presented && w->system_view_visible) {
		comp_macos_frontend_set_system_view(w->frontend, COMP_MACOS_SYSTEM_VIEW_PREPARING);
		w->system_view_visible = false;
	}
	// The camera pass already rendered the drawable; otherwise (no passthrough,
	// or no fresh camera frame) render the private output into it.
	if (w->output != NULL && !camera_presented) {
		VkResult rendered = render_output_present(w->output, index, ct->semaphores.render_complete);
		if (rendered != VK_SUCCESS) {
			COMP_ERROR(ct->c, "WSI output pass failed (%d); retiring target", rendered);
			w->display_lost = true;
			return rendered;
		}
	}
	bool show_system_view =
	    system_view && camera_presented && !w->system_view_visible &&
	    comp_vulkan_passthrough_wait(w->passthrough, index, 16 * U_TIME_1MS_IN_NS) == VK_SUCCESS;
	uint64_t begin = os_monotonic_get_ns();
	VkResult ret = w->ops.present(ct, queue, index, value, desired, slop);
	uint64_t end = os_monotonic_get_ns();
	if (show_system_view && (ret == VK_SUCCESS || ret == VK_SUBOPTIMAL_KHR)) {
		comp_macos_frontend_set_system_view(w->frontend, COMP_MACOS_SYSTEM_VIEW_VISIBLE);
		w->system_view_visible = true;
	}
	if (ret == VK_SUCCESS && composed != VK_SUCCESS && composed != VK_NOT_READY) {
		COMP_ERROR(ct->c, "WSI passthrough failed (%d); acquired image presented after restoration", composed);
		ret = composed;
	}
	if (w->feedback != NULL) {
		fprintf(w->feedback, "submit,%" PRIi64 ",%llu,%" PRIi64 ",0,%llu,%llu,0,0,%d,0,0,%" PRIi64 "\n",
		        w->base.current_frame_id, (unsigned long long)end, desired, (unsigned long long)begin,
		        (unsigned long long)end, ret, slop);
	}
	if (ret == VK_SUCCESS || ret == VK_SUBOPTIMAL_KHR) {
		present_wait_check(w);
	}
	return ret;
}

static void
info_gpu(struct comp_target *ct, int64_t id, int64_t start, int64_t end, int64_t when)
{
	struct comp_window_macos_wsi *w = from_target(ct);
	w->ops.info_gpu(ct, id, start, end, when);
	uint32_t slot = (uint64_t)id % WSI_TIMING_HISTORY;
	if (w->history[slot].valid && w->history[slot].id == id) {
		w->history[slot].gpu_end_ns = end;
		w->history[slot].has_gpu_end = true;
	}
	if (w->gpu != NULL) {
		fprintf(w->gpu, "%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64 "\n", id, start, end, when);
	}
}

static FILE *
open_trace(const char *name, const char *header)
{
	if (!u_timing_trace_enabled()) {
		return NULL;
	}
	FILE *f = u_timing_trace_open(name, 65536);
	if (f != NULL) {
		fprintf(f, "%s\n", header);
	}
	return f;
}

static bool
detect(const struct comp_target_factory *factory, struct comp_compositor *c)
{
	(void)factory;
	(void)c;
	return comp_macos_presenter_is_wsi() && comp_macos_frontend_detect(c);
}

bool
comp_window_macos_wsi_create_hosted(struct comp_compositor *c,
                                    struct u_macos_hosted_client *client,
                                    struct comp_target **out)
{
	struct comp_window_macos_wsi *w = U_TYPED_CALLOC(struct comp_window_macos_wsi);
	if (w == NULL) {
		return false;
	}
	w->hosted_client = client;
	u_macos_hosted_client_reference(client);
	enum comp_macos_presenter mode = comp_macos_presenter_get();
	w->use_cv = mode == COMP_MACOS_PRESENTER_WSI;
	w->calibrate = w->use_cv;
	w->adaptive = mode == COMP_MACOS_PRESENTER_WSI_ADAPTIVE;
	struct u_pc_display_timing_config pacer_config = u_pc_display_timing_get_default_config();
	w->correction.latch_ns = (int64_t)debug_get_num_option_macos_generic_latch_us() * 1000;
	w->correction.neutral_margin_ns = pacer_config.margin_ns;
	w->base_present_offset_ns = pacer_config.present_to_display_offset_ns;
	atomic_init(&w->latest_vblank_ns, 0);
	atomic_init(&w->display_lost, false);
	atomic_init(&w->display_active, true);
	atomic_init(&w->mode_dirty, false);
	comp_target_swapchain_init_and_set_fnptrs(&w->base, w->use_cv ? COMP_TARGET_FORCE_FAKE_DISPLAY_TIMING
	                                                              : COMP_TARGET_USE_DISPLAY_IF_AVAILABLE);
	w->ops = w->base.base;
	struct comp_target *ct = &w->base.base;
	ct->c = c;
	ct->name = "macOS generic Vulkan WSI (experimental)";
	ct->init_pre_vulkan = init_window;
	ct->init_post_vulkan = init_surface;
	ct->destroy = destroy;
	ct->flush = flush_window;
	ct->set_title = set_title;
	ct->create_images = create_images;
	ct->acquire = acquire;
	ct->present = present;
	ct->info_gpu = info_gpu;
	ct->update_timings = update_timings;
	ct->allocate_frame = allocate_frame;
	ct->check_ready = check_ready;
	ct->get_refresh_rates = get_rates;
	ct->get_current_refresh_rate = get_rate;
	ct->request_refresh_rate = request_rate;
	ct->passthrough_unsupported = true;
	const bool owns_camera_view = w->hosted_client == NULL && debug_get_bool_option_macos_wsi_passthrough();
	w->play_area_enabled = owns_camera_view && debug_get_bool_option_macos_play_area();
	if (w->play_area_enabled || (owns_camera_view && debug_get_bool_option_macos_system_passthrough() &&
	                             c->xdev->get_system_passthrough_toggle_count != NULL)) {
		ct->poll_system_view = poll_system_view;
	}
	w->base.on_present_feedback = trace_feedback;
	w->feedback = open_trace("wsi",
	                         "event,frame_id,event_ns,desired_present_ns,actual_present_ns,begin_ns,end_ns,credit_"
	                         "wait_ns,pending,result,earliest_present_ns,present_margin_ns,slop_ns");
	w->acquire = open_trace("wsi_acquire", "frame_id,begin_ns,end_ns,image_index,result");
	w->gpu = open_trace("compositor_gpu", "frame_id,start_ns,end_ns,when_ns");
	w->refresh = open_trace("refresh", "display_period_ns");
	if (w->use_cv) {
		w->vblank = open_trace("cv_vblank", "consumed_ns,vblank_ns,display_period_ns");
	}
	if (w->calibrate) {
		w->offset = open_trace("cv_offset", "frame_id,sample_ns,filtered_ns,sample_count,accepted");
	}
	if (w->adaptive) {
		w->adaptive_trace = open_trace("adaptive_feedback",
		                               "frame_id,delay_ns,raw_margin_ns,margin_ns,has_gpu_end,"
		                               "gpu_end_ns,corrected_actual_ns");
	}
	*out = ct;
	return true;
}

static bool
create(const struct comp_target_factory *factory, struct comp_compositor *c, struct comp_target **out)
{
	(void)factory;
	return comp_window_macos_wsi_create_hosted(c, NULL, out);
}

static const char *device_extensions[] = {VK_EXT_METAL_OBJECTS_EXTENSION_NAME};
static const char *instance_extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
const struct comp_target_factory comp_target_factory_macos_wsi_generic = {
    .name = "macOS generic Vulkan WSI (experimental)",
    .identifier = "macos-wsi-generic",
    .required_instance_extensions = instance_extensions,
    .required_instance_extension_count = ARRAY_SIZE(instance_extensions),
    .optional_device_extensions = device_extensions,
    .optional_device_extension_count = ARRAY_SIZE(device_extensions),
    .disable_peek = true,
    .detect = detect,
    .create_target = create,
};

#pragma clang diagnostic pop
