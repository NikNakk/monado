// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Standalone macOS OpenXR/Metal scene for PS VR2 motion diagnostics.
 *
 * This deliberately depends only on Monado's bundled OpenXR headers at build
 * time. The Khronos OpenXR loader is opened with dlopen at runtime, then the
 * application talks to whichever runtime XR_RUNTIME_JSON selects.
 */

#define XR_USE_GRAPHICS_API_METAL 1
#define XR_NO_PROTOTYPES 1

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_MNDX_foveation_metal.h>

#include "foveation/u_foveation.h"
#include "metal/m_metal_foveation.h"
#include "util/u_file.h"

#include <simd/simd.h>

#include <dlfcn.h>
#include <signal.h>
#include <termios.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <time.h>
#include "psvr2_controller_survey.h"
#include "psvr2_eye_fit_client.h"
#include "psvr2_lens_fit.h"
#include <atomic>
#include <thread>

/*!
 * A zero-initialised OpenXR structure with its type set. The usual
 * `XrFoo x{XR_TYPE_FOO}` leaves the other members to implicit initialisation,
 * which -Wextra reports.
 */
template <typename T>
static T
xr_struct(XrStructureType type)
{
	T value{};
	value.type = type;
	return value;
}

//! Reset an existing OpenXR structure to zero with its type set.
template <typename T>
static void
xr_reset(T &value, XrStructureType type)
{
	value = xr_struct<T>(type);
}

#ifndef PSVR2_OPENXR_LOADER_DEFAULT
#define PSVR2_OPENXR_LOADER_DEFAULT ""
#endif

static volatile sig_atomic_t g_stop_requested = 0;

struct terminal_input_state
{
	bool active = false;
	int old_flags = 0;
	struct termios old_termios = {};
};


struct gpu_timing_state
{
	std::mutex mutex;
	std::vector<double> samples_ms;
};

static gpu_timing_state g_gpu_timing_normal;
static gpu_timing_state g_gpu_timing_foveated_scene;
static gpu_timing_state g_gpu_timing_foveated_resolve;
static gpu_timing_state g_gpu_timing_foveated_standard;

static void
record_gpu_timing(gpu_timing_state &state, const char *label, id<MTLCommandBuffer> command_buffer)
{
	if (command_buffer.status == MTLCommandBufferStatusError) {
		fprintf(stderr, "psvr2-openxr-test: GPU command error: %s\n",
		        command_buffer.error.localizedDescription.UTF8String);
	}
	const CFTimeInterval start = command_buffer.GPUStartTime;
	const CFTimeInterval end = command_buffer.GPUEndTime;
	if (!(end > start)) {
		return;
	}

	std::lock_guard<std::mutex> lock(state.mutex);
	state.samples_ms.push_back((end - start) * 1000.0);
	if (state.samples_ms.size() < 240) {
		return;
	}

	std::vector<double> sorted = state.samples_ms;
	std::sort(sorted.begin(), sorted.end());
	double sum = 0.0;
	for (double value : sorted) {
		sum += value;
	}
	const auto percentile = [&](double fraction) {
		const size_t index =
		    (size_t)fmin((double)(sorted.size() - 1), floor(fraction * (double)(sorted.size() - 1)));
		return sorted[index];
	};
	fprintf(stderr, "psvr2-openxr-test: GPU %s n=%zu mean=%.3fms p50=%.3fms p90=%.3fms p99=%.3fms\n", label,
	        sorted.size(), sum / (double)sorted.size(), percentile(0.50), percentile(0.90), percentile(0.99));
	state.samples_ms.clear();
}

static void
handle_signal(int signal_number)
{
	(void)signal_number;
	g_stop_requested = 1;
}

[[noreturn]] static void
fatal(const char *message)
{
	fprintf(stderr, "psvr2-openxr-test: %s\n", message);
	exit(EXIT_FAILURE);
}

static void
check_xr(XrResult result, const char *operation)
{
	if (XR_FAILED(result)) {
		fprintf(stderr, "psvr2-openxr-test: %s failed with XrResult %d\n", operation, (int)result);
		exit(EXIT_FAILURE);
	}
}

struct xr_api
{
	PFN_xrGetInstanceProcAddr get_instance_proc_addr = nullptr;
	PFN_xrEnumerateInstanceExtensionProperties enumerate_instance_extension_properties = nullptr;
	PFN_xrCreateInstance create_instance = nullptr;
	PFN_xrEnumerateDisplayRefreshRatesFB enumerate_refresh = nullptr;
	PFN_xrGetDisplayRefreshRateFB get_refresh = nullptr;
	PFN_xrRequestDisplayRefreshRateFB request_refresh = nullptr;
	PFN_xrDestroyInstance destroy_instance = nullptr;
	PFN_xrGetInstanceProperties get_instance_properties = nullptr;
	PFN_xrGetSystem get_system = nullptr;
	PFN_xrGetSystemProperties get_system_properties = nullptr;
	PFN_xrCreateFoveationProfileFB create_foveation_profile_fb = nullptr;
	PFN_xrDestroyFoveationProfileFB destroy_foveation_profile_fb = nullptr;
	PFN_xrUpdateSwapchainFB update_swapchain_fb = nullptr;
	PFN_xrGetFoveationEyeTrackedStateMETA get_foveation_eye_tracked_state_meta = nullptr;
	PFN_xrGetFoveationMetalStateMNDX get_foveation_metal_state_mndx = nullptr;
	PFN_xrGetMetalGraphicsRequirementsKHR get_metal_graphics_requirements = nullptr;
	PFN_xrCreateSession create_session = nullptr;
	PFN_xrDestroySession destroy_session = nullptr;
	PFN_xrEnumerateEnvironmentBlendModes enumerate_environment_blend_modes = nullptr;
	PFN_xrEnumerateViewConfigurationViews enumerate_view_configuration_views = nullptr;
	PFN_xrEnumerateSwapchainFormats enumerate_swapchain_formats = nullptr;
	PFN_xrCreateSwapchain create_swapchain = nullptr;
	PFN_xrDestroySwapchain destroy_swapchain = nullptr;
	PFN_xrEnumerateSwapchainImages enumerate_swapchain_images = nullptr;
	PFN_xrCreateReferenceSpace create_reference_space = nullptr;
	PFN_xrDestroySpace destroy_space = nullptr;
	PFN_xrLocateSpace locate_space = nullptr;
	PFN_xrPollEvent poll_event = nullptr;
	PFN_xrBeginSession begin_session = nullptr;
	PFN_xrEndSession end_session = nullptr;
	PFN_xrWaitFrame wait_frame = nullptr;
	PFN_xrBeginFrame begin_frame = nullptr;
	PFN_xrEndFrame end_frame = nullptr;
	PFN_xrLocateViews locate_views = nullptr;
	PFN_xrAcquireSwapchainImage acquire_swapchain_image = nullptr;
	PFN_xrWaitSwapchainImage wait_swapchain_image = nullptr;
	PFN_xrReleaseSwapchainImage release_swapchain_image = nullptr;
	PFN_xrCreateActionSet create_action_set = nullptr;
	PFN_xrDestroyActionSet destroy_action_set = nullptr;
	PFN_xrCreateAction create_action = nullptr;
	PFN_xrDestroyAction destroy_action = nullptr;
	PFN_xrStringToPath string_to_path = nullptr;
	PFN_xrSuggestInteractionProfileBindings suggest_interaction_profile_bindings = nullptr;
	PFN_xrAttachSessionActionSets attach_session_action_sets = nullptr;
	PFN_xrCreateActionSpace create_action_space = nullptr;
	PFN_xrSyncActions sync_actions = nullptr;
	PFN_xrGetActionStatePose get_action_state_pose = nullptr;
	PFN_xrGetActionStateBoolean get_action_state_boolean = nullptr;
	PFN_xrGetActionStateFloat get_action_state_float = nullptr;
	PFN_xrGetActionStateVector2f get_action_state_vector2f = nullptr;
	PFN_xrGetCurrentInteractionProfile get_current_interaction_profile = nullptr;
	PFN_xrPathToString path_to_string = nullptr;
	PFN_xrCreatePassthroughFB create_passthrough = nullptr;
	PFN_xrDestroyPassthroughFB destroy_passthrough = nullptr;
	PFN_xrPassthroughStartFB passthrough_start = nullptr;
	PFN_xrCreatePassthroughLayerFB create_passthrough_layer = nullptr;
	PFN_xrDestroyPassthroughLayerFB destroy_passthrough_layer = nullptr;
	PFN_xrPassthroughLayerResumeFB passthrough_layer_resume = nullptr;
};

template <typename T>
static void
load_xr_proc(PFN_xrGetInstanceProcAddr get_instance_proc_addr, XrInstance instance, const char *name, T *out_function)
{
	PFN_xrVoidFunction function = nullptr;
	XrResult result = get_instance_proc_addr(instance, name, &function);
	if (XR_FAILED(result) || function == nullptr) {
		fprintf(stderr, "psvr2-openxr-test: could not load %s (XrResult %d)\n", name, (int)result);
		exit(EXIT_FAILURE);
	}
	*out_function = reinterpret_cast<T>(function);
}

struct loader_handle
{
	void *handle = nullptr;
	std::string path;
};

static loader_handle
open_openxr_loader(const char *command_line_path)
{
	std::vector<std::string> candidates;
	if (command_line_path != nullptr && command_line_path[0] != '\0') {
		candidates.emplace_back(command_line_path);
	}
	const char *environment_path = getenv("PSVR2_OPENXR_LOADER");
	if (environment_path != nullptr && environment_path[0] != '\0') {
		candidates.emplace_back(environment_path);
	}
	if (PSVR2_OPENXR_LOADER_DEFAULT[0] != '\0') {
		candidates.emplace_back(PSVR2_OPENXR_LOADER_DEFAULT);
	}
	candidates.emplace_back("libopenxr_loader.1.dylib");
	candidates.emplace_back("libopenxr_loader.dylib");
	candidates.emplace_back("/opt/homebrew/lib/libopenxr_loader.1.dylib");
	candidates.emplace_back("/opt/homebrew/lib/libopenxr_loader.dylib");
	candidates.emplace_back("/usr/local/lib/libopenxr_loader.1.dylib");
	candidates.emplace_back("/usr/local/lib/libopenxr_loader.dylib");

	for (const std::string &candidate : candidates) {
		void *handle = dlopen(candidate.c_str(), RTLD_NOW | RTLD_LOCAL);
		if (handle != nullptr) {
			return {handle, candidate};
		}
	}

	fprintf(stderr,
	        "psvr2-openxr-test: could not find the Khronos OpenXR loader.\n"
	        "Set PSVR2_OPENXR_LOADER=/path/to/libopenxr_loader.1.dylib or pass --loader PATH.\n");
	exit(EXIT_FAILURE);
}

static void
load_global_xr_functions(loader_handle &loader, xr_api &xr)
{
	void *symbol = dlsym(loader.handle, "xrGetInstanceProcAddr");
	if (symbol == nullptr) {
		fatal("OpenXR loader does not export xrGetInstanceProcAddr");
	}
	xr.get_instance_proc_addr = reinterpret_cast<PFN_xrGetInstanceProcAddr>(symbol);
	load_xr_proc(xr.get_instance_proc_addr, XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties",
	             &xr.enumerate_instance_extension_properties);
	load_xr_proc(xr.get_instance_proc_addr, XR_NULL_HANDLE, "xrCreateInstance", &xr.create_instance);
}

static void
load_instance_xr_functions(xr_api &xr, XrInstance instance)
{
#define LOAD_XR(name, member) load_xr_proc(xr.get_instance_proc_addr, instance, name, &xr.member)
	LOAD_XR("xrDestroyInstance", destroy_instance);
	LOAD_XR("xrGetInstanceProperties", get_instance_properties);
	LOAD_XR("xrGetSystem", get_system);
	LOAD_XR("xrGetSystemProperties", get_system_properties);
	LOAD_XR("xrGetMetalGraphicsRequirementsKHR", get_metal_graphics_requirements);
	LOAD_XR("xrCreateSession", create_session);
	LOAD_XR("xrDestroySession", destroy_session);
	LOAD_XR("xrEnumerateEnvironmentBlendModes", enumerate_environment_blend_modes);
	LOAD_XR("xrEnumerateViewConfigurationViews", enumerate_view_configuration_views);
	LOAD_XR("xrEnumerateSwapchainFormats", enumerate_swapchain_formats);
	LOAD_XR("xrCreateSwapchain", create_swapchain);
	LOAD_XR("xrDestroySwapchain", destroy_swapchain);
	LOAD_XR("xrEnumerateSwapchainImages", enumerate_swapchain_images);
	LOAD_XR("xrCreateReferenceSpace", create_reference_space);
	LOAD_XR("xrDestroySpace", destroy_space);
	LOAD_XR("xrLocateSpace", locate_space);
	LOAD_XR("xrPollEvent", poll_event);
	LOAD_XR("xrBeginSession", begin_session);
	LOAD_XR("xrEndSession", end_session);
	LOAD_XR("xrWaitFrame", wait_frame);
	LOAD_XR("xrBeginFrame", begin_frame);
	LOAD_XR("xrEndFrame", end_frame);
	LOAD_XR("xrLocateViews", locate_views);
	LOAD_XR("xrAcquireSwapchainImage", acquire_swapchain_image);
	LOAD_XR("xrWaitSwapchainImage", wait_swapchain_image);
	LOAD_XR("xrReleaseSwapchainImage", release_swapchain_image);
	LOAD_XR("xrCreateActionSet", create_action_set);
	LOAD_XR("xrDestroyActionSet", destroy_action_set);
	LOAD_XR("xrCreateAction", create_action);
	LOAD_XR("xrDestroyAction", destroy_action);
	LOAD_XR("xrStringToPath", string_to_path);
	LOAD_XR("xrSuggestInteractionProfileBindings", suggest_interaction_profile_bindings);
	LOAD_XR("xrAttachSessionActionSets", attach_session_action_sets);
	LOAD_XR("xrCreateActionSpace", create_action_space);
	LOAD_XR("xrSyncActions", sync_actions);
	LOAD_XR("xrGetActionStatePose", get_action_state_pose);
	LOAD_XR("xrGetActionStateBoolean", get_action_state_boolean);
	LOAD_XR("xrGetActionStateFloat", get_action_state_float);
	LOAD_XR("xrGetActionStateVector2f", get_action_state_vector2f);
	LOAD_XR("xrGetCurrentInteractionProfile", get_current_interaction_profile);
	LOAD_XR("xrPathToString", path_to_string);
#undef LOAD_XR
}

static simd_float3
make_float3(float x, float y, float z)
{
	simd_float3 value = {x, y, z};
	return value;
}

static simd_float4
make_float4(float x, float y, float z, float w)
{
	simd_float4 value = {x, y, z, w};
	return value;
}

static simd_float3
xr_position(const XrVector3f &position)
{
	return make_float3(position.x, position.y, position.z);
}

static simd_float3
rotate_vector(const XrQuaternionf &orientation, simd_float3 vector)
{
	simd_float3 q = make_float3(orientation.x, orientation.y, orientation.z);
	simd_float3 twice_cross = 2.0f * simd_cross(q, vector);
	return vector + orientation.w * twice_cross + simd_cross(q, twice_cross);
}

static matrix_float4x4
projection_matrix(const XrFovf &fov, float near_z, float far_z)
{
	const float left = tanf(fov.angleLeft);
	const float right = tanf(fov.angleRight);
	const float down = tanf(fov.angleDown);
	const float up = tanf(fov.angleUp);
	const float width = right - left;
	const float height = up - down;

	matrix_float4x4 matrix = {};
	matrix.columns[0] = make_float4(2.0f / width, 0.0f, 0.0f, 0.0f);
	matrix.columns[1] = make_float4(0.0f, 2.0f / height, 0.0f, 0.0f);
	matrix.columns[2] = make_float4((right + left) / width, (up + down) / height, far_z / (near_z - far_z), -1.0f);
	matrix.columns[3] = make_float4(0.0f, 0.0f, (far_z * near_z) / (near_z - far_z), 0.0f);
	return matrix;
}

static matrix_float4x4
view_matrix(const XrPosef &pose)
{
	const simd_float3 right = rotate_vector(pose.orientation, make_float3(1.0f, 0.0f, 0.0f));
	const simd_float3 up = rotate_vector(pose.orientation, make_float3(0.0f, 1.0f, 0.0f));
	const simd_float3 back = rotate_vector(pose.orientation, make_float3(0.0f, 0.0f, 1.0f));
	const simd_float3 position = xr_position(pose.position);

	matrix_float4x4 matrix = {};
	matrix.columns[0] = make_float4(right.x, up.x, back.x, 0.0f);
	matrix.columns[1] = make_float4(right.y, up.y, back.y, 0.0f);
	matrix.columns[2] = make_float4(right.z, up.z, back.z, 0.0f);
	matrix.columns[3] =
	    make_float4(-simd_dot(right, position), -simd_dot(up, position), -simd_dot(back, position), 1.0f);
	return matrix;
}

struct alignas(16) instance_data
{
	matrix_float4x4 model;
	simd_float4 color;
};

struct diagnostic_scene
{
	bool initialized = false;
	simd_float3 origin = {};
	simd_float3 right = {};
	simd_float3 up = {};
	simd_float3 forward = {};
	std::vector<instance_data> world_instances;
};

static matrix_float4x4
basis_model(simd_float3 position, simd_float3 right, simd_float3 up, simd_float3 back, simd_float3 scale)
{
	matrix_float4x4 matrix = {};
	matrix.columns[0] = make_float4(right.x * scale.x, right.y * scale.x, right.z * scale.x, 0.0f);
	matrix.columns[1] = make_float4(up.x * scale.y, up.y * scale.y, up.z * scale.y, 0.0f);
	matrix.columns[2] = make_float4(back.x * scale.z, back.y * scale.z, back.z * scale.z, 0.0f);
	matrix.columns[3] = make_float4(position.x, position.y, position.z, 1.0f);
	return matrix;
}

static void
add_world_box(diagnostic_scene &scene, float x, float y, float z, simd_float3 scale, simd_float4 color)
{
	const simd_float3 position = scene.origin + scene.right * x + scene.up * y + scene.forward * z;
	const simd_float3 back = -scene.forward;
	scene.world_instances.push_back({basis_model(position, scene.right, scene.up, back, scale), color});
}

static std::array<uint8_t, 7>
glyph_5x7(char c)
{
	switch (c) {
	case 'B': return {0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e};
	case 'J': return {0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0c};
	case 'Q': return {0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d};
	case 'U': return {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e};
	case 'W': return {0x11, 0x11, 0x11, 0x15, 0x15, 0x1b, 0x11};
	case 'Z': return {0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f};
	case '0': return {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e};
	case '4': return {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02};
	case '5': return {0x1f, 0x10, 0x10, 0x1e, 0x01, 0x01, 0x1e};
	case '6': return {0x0e, 0x10, 0x10, 0x1e, 0x11, 0x11, 0x0e};
	case '7': return {0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08};
	case '8': return {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e};
	case '9': return {0x0e, 0x11, 0x11, 0x0f, 0x01, 0x01, 0x0e};
	case '+': return {0, 0, 0x04, 0x0e, 0x04, 0, 0};
	case '.': return {0, 0, 0, 0, 0, 0, 0x04};
	case '/': return {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10};
	case '-': return {0, 0, 0, 0x1f, 0, 0, 0};
	case 'A': return {0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11};
	case 'C': return {0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e};
	case 'G': return {0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f};
	case 'K': return {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11};
	case 'D': return {0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e};
	case 'E': return {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f};
	case 'F': return {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10};
	case 'H': return {0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11};
	case 'I': return {0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x1f};
	case 'L': return {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f};
	case 'M': return {0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11};
	case 'N': return {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11};
	case 'O': return {0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e};
	case 'P': return {0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10};
	case 'R': return {0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11};
	case 'S': return {0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e};
	case 'T': return {0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04};
	case 'V': return {0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04};
	case 'X': return {0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11};
	case 'Y': return {0x11, 0x11, 0x0a, 0x04, 0x04, 0x04, 0x04};
	case '1': return {0x04, 0x0c, 0x14, 0x04, 0x04, 0x04, 0x1f};
	case '2': return {0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f};
	case '3': return {0x1e, 0x01, 0x01, 0x0e, 0x01, 0x01, 0x1e};
	default: return {0, 0, 0, 0, 0, 0, 0};
	}
}

static void
add_world_text(
    diagnostic_scene &scene, float center_x, float center_y, float z, float pixel, const char *text, simd_float4 color)
{
	const size_t length = strlen(text);
	if (length == 0) {
		return;
	}
	const float advance = 6.0f * pixel;
	const float total_width = advance * (float)length - pixel;
	const float left = center_x - 0.5f * total_width;
	const float top = center_y + 3.5f * pixel;
	const float glyph_depth = 0.008f;
	const float block = pixel * 0.82f;

	for (size_t index = 0; index < length; ++index) {
		const auto rows = glyph_5x7(text[index]);
		for (int row = 0; row < 7; ++row) {
			for (int column = 0; column < 5; ++column) {
				if ((rows[row] & (1u << (4 - column))) == 0) {
					continue;
				}
				const float x = left + (float)index * advance + ((float)column + 0.5f) * pixel;
				const float y = top - ((float)row + 0.5f) * pixel;
				add_world_box(scene, x, y, z, make_float3(block, block, glyph_depth), color);
			}
		}
	}
}

using diagnostic_scene_augment_fn = void (*)(diagnostic_scene &);
static diagnostic_scene_augment_fn g_diagnostic_scene_augment = nullptr;

static void
initialize_scene(diagnostic_scene &scene, const XrPosef &head_pose)
{
	scene.origin = xr_position(head_pose.position);
	scene.up = make_float3(0.0f, 1.0f, 0.0f);
	scene.forward = rotate_vector(head_pose.orientation, make_float3(0.0f, 0.0f, -1.0f));
	scene.forward.y = 0.0f;
	if (simd_length(scene.forward) < 0.001f) {
		scene.forward = make_float3(0.0f, 0.0f, -1.0f);
	} else {
		scene.forward = simd_normalize(scene.forward);
	}
	scene.right = simd_normalize(simd_cross(scene.forward, scene.up));

	const simd_float4 ground_color = make_float4(0.12f, 0.38f, 0.42f, 1.0f);
	const simd_float4 marker_color = make_float4(0.82f, 0.86f, 0.90f, 1.0f);
	const simd_float4 front_color = make_float4(1.0f, 0.78f, 0.16f, 1.0f);
	const simd_float4 right_color = make_float4(0.28f, 0.92f, 0.46f, 1.0f);
	const simd_float4 back_color = make_float4(0.22f, 0.64f, 1.0f, 1.0f);
	const simd_float4 left_color = make_float4(0.86f, 0.42f, 0.98f, 1.0f);
	const simd_float4 near_color = make_float4(0.28f, 0.92f, 0.46f, 1.0f);
	const simd_float4 mid_color = make_float4(0.22f, 0.64f, 1.0f, 1.0f);
	const simd_float4 far_color = make_float4(0.86f, 0.42f, 0.98f, 1.0f);

	// Two circular ground-reference bands make translation/parallax visible in
	// every yaw direction without a forward-only floor grid.
	const float floor_y = -0.80f;
	for (int angle_degrees = 0; angle_degrees < 360; angle_degrees += 15) {
		const float radians = (float)angle_degrees * (float)M_PI / 180.0f;
		for (float radius : {1.25f, 3.75f}) {
			add_world_box(scene, sinf(radians) * radius, floor_y, cosf(radians) * radius,
			              make_float3(0.045f, 0.010f, 0.045f), ground_color);
		}
	}

	// A complete 360-degree marker ring. Five markers at each 15-degree sector
	// make the scene equally useful for central and peripheral comparisons even
	// after a 90-, 180-, or 270-degree yaw from the starting orientation.
	const float marker_radius = 2.4f;
	for (int angle_degrees = 0; angle_degrees < 360; angle_degrees += 15) {
		const float radians = (float)angle_degrees * (float)M_PI / 180.0f;
		const float x = sinf(radians) * marker_radius;
		const float z = cosf(radians) * marker_radius;
		simd_float4 sector_color = marker_color;
		if (angle_degrees == 0) {
			sector_color = front_color;
		} else if (angle_degrees == 90) {
			sector_color = right_color;
		} else if (angle_degrees == 180) {
			sector_color = back_color;
		} else if (angle_degrees == 270) {
			sector_color = left_color;
		}
		for (int y_step = -2; y_step <= 2; ++y_step) {
			const bool cardinal_centre = y_step == 0 && (angle_degrees % 90) == 0;
			const float size = cardinal_centre ? 0.085f : 0.050f;
			add_world_box(scene, x, 0.30f * (float)y_step, z, make_float3(size, size, size), sector_color);
		}
	}

	// Constant-angular-size depth targets every 60 degrees. Their physical size
	// grows with distance, giving the same near/far diagnostic anywhere around
	// a broad yaw sweep rather than only around initial forward.
	const std::array<float, 4> distances = {0.75f, 1.5f, 3.0f, 6.0f};
	for (size_t distance_index = 0; distance_index < distances.size(); ++distance_index) {
		const float distance = distances[distance_index];
		const float size = std::max(0.026f, distance * 0.035f);
		const simd_float4 color = distance_index == 0 ? near_color : distance_index < 3 ? mid_color : far_color;
		for (int angle_degrees = 0; angle_degrees < 360; angle_degrees += 60) {
			const float radians = (float)angle_degrees * (float)M_PI / 180.0f;
			add_world_box(scene, sinf(radians) * distance, 0.72f, cosf(radians) * distance,
			              make_float3(size, size, size), color);
		}
	}

	// Tall cardinal references make the initial forward/right/back/left axes
	// easy to reacquire during large yaw sweeps. Colour encodes the sector.
	const std::array<simd_float4, 4> cardinal_colors = {front_color, right_color, back_color, left_color};
	for (size_t cardinal = 0; cardinal < cardinal_colors.size(); ++cardinal) {
		const float radians = (float)(cardinal * 90) * (float)M_PI / 180.0f;
		add_world_box(scene, sinf(radians) * 2.65f, 0.0f, cosf(radians) * 2.65f,
		              make_float3(0.035f, 1.25f, 0.035f), cardinal_colors[cardinal]);
	}

	// High-detail foveation wall on the initial forward axis. The left targets
	// retain broad-spectrum procedural detail; the right side is now a text
	// acuity chart. The previous radial/bar targets produced obvious moire even
	// without foveation, so they were poor discriminators for the VRR path.
	const float detail_z = 2.75f;
	const simd_float3 detail_scale = make_float3(0.72f, 0.44f, 0.012f);
	add_world_box(scene, -0.78f, +0.50f, detail_z, detail_scale, make_float4(1.0f, 1.0f, 1.0f, 2.0f));
	add_world_box(scene, -0.78f, -0.50f, detail_z, detail_scale, make_float4(1.0f, 1.0f, 1.0f, 4.0f));

	// Dark backing board for high-contrast text. Glyphs are actual world-space
	// geometry rather than another high-frequency procedural pattern, making
	// legibility a more useful subjective comparison between normal and fused.
	add_world_box(scene, +0.78f, 0.00f, 2.77f, make_float3(1.35f, 1.18f, 0.010f),
	              make_float4(0.035f, 0.040f, 0.050f, 1.0f));
	const simd_float4 text_white = make_float4(0.96f, 0.97f, 1.0f, 1.0f);
	const simd_float4 text_dim = make_float4(0.58f, 0.62f, 0.68f, 1.0f);
	add_world_text(scene, +0.78f, +0.38f, 2.74f, 0.024f, "FOVEATION", text_white);
	add_world_text(scene, +0.78f, +0.15f, 2.74f, 0.018f, "SHARP TEXT", text_white);
	add_world_text(scene, +0.78f, -0.05f, 2.74f, 0.014f, "SMALL TYPE", text_white);
	add_world_text(scene, +0.78f, -0.23f, 2.74f, 0.011f, "READ THIS", text_dim);
	add_world_text(scene, +0.78f, -0.39f, 2.74f, 0.0085f, "FINE 123", text_white);

	// Retain a world-locked fixation cross on the initial forward axis. The
	// magenta head-locked cross remains available independently in every view.
	add_world_box(scene, 0.0f, 0.0f, 2.0f, make_float3(0.30f, 0.018f, 0.018f), front_color);
	add_world_box(scene, 0.0f, 0.0f, 2.0f, make_float3(0.018f, 0.30f, 0.018f), front_color);

	scene.initialized = true;
	fprintf(stderr, "psvr2-openxr-test: diagnostic world contains %zu world-locked boxes over 360 degrees\n",
	        scene.world_instances.size());
	fprintf(stderr,
	        "psvr2-openxr-test: foveation detail wall added at 2.75 m — checker, multiscale, text acuity chart\n");

	if (g_diagnostic_scene_augment != nullptr) {
		g_diagnostic_scene_augment(scene);
	}
}

static void
append_head_locked_cross(std::vector<instance_data> &instances, const XrPosef &head_pose)
{
	const simd_float3 head_position = xr_position(head_pose.position);
	const simd_float3 right = rotate_vector(head_pose.orientation, make_float3(1.0f, 0.0f, 0.0f));
	const simd_float3 up = rotate_vector(head_pose.orientation, make_float3(0.0f, 1.0f, 0.0f));
	const simd_float3 back = rotate_vector(head_pose.orientation, make_float3(0.0f, 0.0f, 1.0f));
	const simd_float3 centre =
	    head_position + rotate_vector(head_pose.orientation, make_float3(0.0f, 0.0f, -0.55f));
	const simd_float4 color = make_float4(1.0f, 0.12f, 0.55f, 1.0f);

	instances.push_back({basis_model(centre, right, up, back, make_float3(0.090f, 0.006f, 0.006f)), color});
	instances.push_back({basis_model(centre, right, up, back, make_float3(0.006f, 0.090f, 0.006f)), color});
	instances.push_back({basis_model(centre, right, up, back, make_float3(0.012f, 0.012f, 0.012f)), color});
}

static const simd_float4 k_cube_vertices[] = {
    // -Z
    {-0.5f, -0.5f, -0.5f, 1.0f},
    {0.5f, 0.5f, -0.5f, 1.0f},
    {0.5f, -0.5f, -0.5f, 1.0f},
    {-0.5f, -0.5f, -0.5f, 1.0f},
    {-0.5f, 0.5f, -0.5f, 1.0f},
    {0.5f, 0.5f, -0.5f, 1.0f},
    // +Z
    {-0.5f, -0.5f, 0.5f, 1.0f},
    {0.5f, -0.5f, 0.5f, 1.0f},
    {0.5f, 0.5f, 0.5f, 1.0f},
    {-0.5f, -0.5f, 0.5f, 1.0f},
    {0.5f, 0.5f, 0.5f, 1.0f},
    {-0.5f, 0.5f, 0.5f, 1.0f},
    // -X
    {-0.5f, -0.5f, -0.5f, 1.0f},
    {-0.5f, -0.5f, 0.5f, 1.0f},
    {-0.5f, 0.5f, 0.5f, 1.0f},
    {-0.5f, -0.5f, -0.5f, 1.0f},
    {-0.5f, 0.5f, 0.5f, 1.0f},
    {-0.5f, 0.5f, -0.5f, 1.0f},
    // +X
    {0.5f, -0.5f, -0.5f, 1.0f},
    {0.5f, 0.5f, 0.5f, 1.0f},
    {0.5f, -0.5f, 0.5f, 1.0f},
    {0.5f, -0.5f, -0.5f, 1.0f},
    {0.5f, 0.5f, -0.5f, 1.0f},
    {0.5f, 0.5f, 0.5f, 1.0f},
    // -Y
    {-0.5f, -0.5f, -0.5f, 1.0f},
    {0.5f, -0.5f, 0.5f, 1.0f},
    {-0.5f, -0.5f, 0.5f, 1.0f},
    {-0.5f, -0.5f, -0.5f, 1.0f},
    {0.5f, -0.5f, -0.5f, 1.0f},
    {0.5f, -0.5f, 0.5f, 1.0f},
    // +Y
    {-0.5f, 0.5f, -0.5f, 1.0f},
    {-0.5f, 0.5f, 0.5f, 1.0f},
    {0.5f, 0.5f, 0.5f, 1.0f},
    {-0.5f, 0.5f, -0.5f, 1.0f},
    {0.5f, 0.5f, 0.5f, 1.0f},
    {0.5f, 0.5f, -0.5f, 1.0f},
};

static const char *k_metal_shader = R"METAL(
#include <metal_stdlib>
using namespace metal;

struct InstanceData {
    float4x4 model;
    float4 color;
};

struct VertexOut {
    float4 position [[position]];
    float4 color;
    float3 local_position;
};

vertex VertexOut vertex_main(uint vertex_id [[vertex_id]],
                             uint instance_id [[instance_id]],
                             const device float4 *vertices [[buffer(0)]],
                             const device InstanceData *instances [[buffer(1)]],
                             constant float4x4 &view_projection [[buffer(2)]])
{
    VertexOut out;
    out.position = view_projection * instances[instance_id].model * vertices[vertex_id];
    out.color = instances[instance_id].color;
    out.local_position = vertices[vertex_id].xyz;
    return out;
}

static float detail_hash(float2 p)
{
    return fract(sin(dot(p, float2(127.1, 311.7))) * 43758.5453);
}

fragment float4 fragment_main(VertexOut in [[stage_in]])
{
    const float pattern = in.color.a;
    if (pattern < 1.5) {
        return float4(in.color.rgb, 1.0);
    }

    // Object-space coordinates are stable in the world and independent of
    // swapchain resolution. The thin diagnostic panels use their XY face.
    const float2 uv = in.local_position.xy + 0.5;

    if (pattern < 2.5) {
        // Fine two-frequency checkerboard: the coarse component remains easy
        // to follow while the fine component exposes peripheral resolution.
        const float coarse = fmod(floor(uv.x * 24.0) + floor(uv.y * 16.0), 2.0);
        const float fine = fmod(floor(uv.x * 120.0) + floor(uv.y * 80.0), 2.0);
        const float v = mix(0.10, 0.95, mix(coarse, fine, 0.70));
        return float4(v, v, v, 1.0);
    }

    if (pattern < 3.5) {
        // Siemens-star-like angular spokes plus concentric rings. These are
        // especially sensitive to foveation blur, shimmer and reconstruction.
        const float2 p = uv - 0.5;
        const float angle = atan2(p.y, p.x);
        const float radius = length(p);
        const float spokes = step(0.5, fract((angle + M_PI_F) * (96.0 / (2.0 * M_PI_F))));
        const float rings = step(0.5, fract(radius * 96.0));
        const float v = mix(spokes, 1.0 - spokes, rings);
        return float4(v, v, v, 1.0);
    }

    if (pattern < 4.5) {
        // Deterministic multiscale "natural-detail" texture. It deliberately
        // combines large structure with very fine contrast so gaze-contingent
        // quality changes are visible without loading an external asset.
        const float2 p0 = floor(uv * float2(32.0, 24.0));
        const float2 p1 = floor(uv * float2(96.0, 72.0));
        const float2 p2 = floor(uv * float2(192.0, 144.0));
        float v = 0.45 * detail_hash(p0) + 0.35 * detail_hash(p1) + 0.20 * detail_hash(p2);
        const float edge = smoothstep(0.42, 0.58, v);
        return float4(0.15 + 0.80 * edge,
                      0.10 + 0.65 * v,
                      0.20 + 0.70 * (1.0 - edge),
                      1.0);
    }

    // Dense orientation/acuity bars at several spatial frequencies.
    const float band = floor(uv.y * 8.0);
    const float frequency = exp2(4.0 + min(band, 7.0) * 0.45);
    const bool vertical = fmod(band, 2.0) < 1.0;
    const float coord = vertical ? uv.x : uv.y;
    const float bars = step(0.5, fract(coord * frequency));
    return float4(float3(bars), 1.0);
}

struct FoveationVertexOut {
    float4 position [[position]];
};

vertex FoveationVertexOut foveation_resolve_vertex(uint vertex_id [[vertex_id]])
{
    const float2 positions[3] = {
        float2(-1.0, -1.0),
        float2( 3.0, -1.0),
        float2(-1.0,  3.0),
    };
    FoveationVertexOut out;
    out.position = float4(positions[vertex_id], 0.0, 1.0);
    return out;
}

fragment float4 foveation_resolve_fragment(
    FoveationVertexOut in [[stage_in]],
    constant rasterization_rate_map_data &rate_data [[buffer(0)]],
    texture2d<float> intermediate [[texture(0)]])
{
    constexpr sampler s(coord::pixel, address::clamp_to_edge, filter::linear);
    rasterization_rate_map_decoder decoder(rate_data);
    float2 physical = decoder.map_screen_to_physical_coordinates(in.position.xy);
    return intermediate.sample(s, physical);
}
)METAL";

struct metal_renderer
{
	id<MTLRenderPipelineState> pipeline = nil;
	id<MTLRenderPipelineState> foveation_resolve_pipeline = nil;
	id<MTLDepthStencilState> depth_state = nil;
	id<MTLBuffer> cube_vertex_buffer = nil;
	id<MTLBuffer> instance_buffer = nil;
	size_t max_instances = 4096;

	void
	initialize(id<MTLDevice> device, MTLPixelFormat color_format)
	{
		NSError *error = nil;
		NSString *source = [NSString stringWithUTF8String:k_metal_shader];
		id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
		if (library == nil) {
			fprintf(stderr, "psvr2-openxr-test: Metal shader compilation failed: %s\n",
			        error != nil ? [[error localizedDescription] UTF8String] : "unknown error");
			exit(EXIT_FAILURE);
		}
		id<MTLFunction> vertex_function = [library newFunctionWithName:@"vertex_main"];
		id<MTLFunction> fragment_function = [library newFunctionWithName:@"fragment_main"];
		if (vertex_function == nil || fragment_function == nil) {
			fatal("could not find compiled Metal shader entry points");
		}

		MTLRenderPipelineDescriptor *pipeline_descriptor = [[MTLRenderPipelineDescriptor alloc] init];
		pipeline_descriptor.vertexFunction = vertex_function;
		pipeline_descriptor.fragmentFunction = fragment_function;
		pipeline_descriptor.colorAttachments[0].pixelFormat = color_format;
		pipeline_descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
		pipeline = [device newRenderPipelineStateWithDescriptor:pipeline_descriptor error:&error];
		[pipeline_descriptor release];
		[vertex_function release];
		[fragment_function release];
		if (pipeline == nil) {
			fprintf(stderr, "psvr2-openxr-test: Metal pipeline creation failed: %s\n",
			        error != nil ? [[error localizedDescription] UTF8String] : "unknown error");
			exit(EXIT_FAILURE);
		}

		id<MTLFunction> resolve_vertex = [library newFunctionWithName:@"foveation_resolve_vertex"];
		id<MTLFunction> resolve_fragment = [library newFunctionWithName:@"foveation_resolve_fragment"];
		if (resolve_vertex == nil || resolve_fragment == nil) {
			fatal("could not find foveation resolve Metal shader entry points");
		}
		MTLRenderPipelineDescriptor *resolve_descriptor = [[MTLRenderPipelineDescriptor alloc] init];
		resolve_descriptor.vertexFunction = resolve_vertex;
		resolve_descriptor.fragmentFunction = resolve_fragment;
		resolve_descriptor.colorAttachments[0].pixelFormat = color_format;
		foveation_resolve_pipeline = [device newRenderPipelineStateWithDescriptor:resolve_descriptor
		                                                                    error:&error];
		[resolve_descriptor release];
		[resolve_vertex release];
		[resolve_fragment release];
		[library release];
		if (foveation_resolve_pipeline == nil) {
			fprintf(stderr, "psvr2-openxr-test: Metal foveation resolve pipeline creation failed: %s\n",
			        error != nil ? [[error localizedDescription] UTF8String] : "unknown error");
			exit(EXIT_FAILURE);
		}

		MTLDepthStencilDescriptor *depth_descriptor = [[MTLDepthStencilDescriptor alloc] init];
		depth_descriptor.depthCompareFunction = MTLCompareFunctionLess;
		depth_descriptor.depthWriteEnabled = YES;
		depth_state = [device newDepthStencilStateWithDescriptor:depth_descriptor];
		[depth_descriptor release];
		if (depth_state == nil) {
			fatal("could not create Metal depth state");
		}

		cube_vertex_buffer = [device newBufferWithBytes:k_cube_vertices
		                                         length:sizeof(k_cube_vertices)
		                                        options:MTLResourceStorageModeShared];
		instance_buffer = [device newBufferWithLength:max_instances * sizeof(instance_data)
		                                      options:MTLResourceStorageModeShared];
		if (cube_vertex_buffer == nil || instance_buffer == nil) {
			fatal("could not allocate Metal geometry buffers");
		}
	}

	void
	shutdown()
	{
		[instance_buffer release];
		instance_buffer = nil;
		[cube_vertex_buffer release];
		cube_vertex_buffer = nil;
		[depth_state release];
		depth_state = nil;
		[foveation_resolve_pipeline release];
		foveation_resolve_pipeline = nil;
		[pipeline release];
		pipeline = nil;
	}
};

struct view_swapchain
{
	XrSwapchain handle = XR_NULL_HANDLE;
	XrSwapchain depth_handle = XR_NULL_HANDLE;
	uint32_t width = 0;
	uint32_t height = 0;
	std::vector<XrSwapchainImageMetalKHR> images;
	std::vector<XrSwapchainImageMetalKHR> depth_images;
	id<MTLTexture> depth_texture = nil;

	id<MTLRasterizationRateMap> foveation_rate_map = nil;
	id<MTLBuffer> foveation_rate_data = nil;
	id<MTLTexture> foveation_color_texture = nil;
	id<MTLTexture> foveation_depth_texture = nil;
	int foveation_zone_x = -1;
	int foveation_zone_y = -1;
	uint32_t foveation_physical_width = 0;
	uint32_t foveation_physical_height = 0;
	uint32_t foveation_profile_revision = 0;

	// Borrowed from the runtime-owned standard FB/META Metal transport.
	id<MTLRasterizationRateMap> standard_foveation_rate_map = nil;
	uint32_t standard_foveation_revision = 0;
	uint32_t standard_foveation_physical_width = 0;
	uint32_t standard_foveation_physical_height = 0;
};

struct gaze_calibration_target
{
	float yaw_deg;
	float pitch_deg;
};

struct gaze_calibration_state
{
	size_t target_index = 0;
	XrTime target_started = 0;
	std::vector<float> current_yaw_samples;
	std::vector<float> current_pitch_samples;
	std::vector<float> measured_yaw;
	std::vector<float> measured_pitch;
	float prior_yaw_gain = 1.0f;
	float prior_yaw_offset_deg = 0.0f;
	float prior_pitch_gain = 1.0f;
	float prior_pitch_offset_deg = 0.0f;
	bool prior_loaded = false;
	bool finished = false;
};

static const std::array<gaze_calibration_target, 9> k_gaze_calibration_targets = {{
    {0.0f, 0.0f},
    {-20.0f, 15.0f},
    {20.0f, -15.0f},
    {-20.0f, 0.0f},
    {20.0f, 0.0f},
    {20.0f, 15.0f},
    {-20.0f, -15.0f},
    {0.0f, 15.0f},
    {0.0f, -15.0f},
}};

enum class eye_setup_mode
{
	none,
	lens,
	calibrate,
	verify,
};

enum class eye_setup_phase
{
	ready,
	sampling,
	review,
	retry,
};

struct gaze_correction
{
	float yaw_gain = 1.0f;
	float yaw_offset = 0.0f;
	float pitch_gain = 1.0f;
	float pitch_offset = 0.0f;
	float yaw_rms = 0.0f;
	float pitch_rms = 0.0f;
};

class eye_fit_monitor
{
public:
	~eye_fit_monitor()
	{
		stop();
	}

	void
	start()
	{
		if (worker.joinable()) {
			return;
		}
		worker = std::thread([this] {
			eye_fit_client *client = eye_fit_client_open();
			if (client == nullptr) {
				return;
			}
			eye_fit_reading previous{};
			while (!stopping.load()) {
				eye_fit_reading next{};
				if (!eye_fit_client_read(client, &next)) {
					publish({});
					break;
				}
				for (unsigned i = 0; i < 2; ++i) {
					if ((previous.valid_eyes & next.valid_eyes & (1u << i)) != 0) {
						next.x_mm[i] =
						    previous.x_mm[i] + 0.4f * (next.x_mm[i] - previous.x_mm[i]);
						next.y_mm[i] =
						    previous.y_mm[i] + 0.4f * (next.y_mm[i] - previous.y_mm[i]);
					}
				}
				publish(next);
				previous = next;
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
			}
			eye_fit_client_close(client);
		});
	}

	void
	stop()
	{
		stopping.store(true);
		if (worker.joinable()) {
			worker.join();
		}
	}

	eye_fit_reading
	snapshot()
	{
		std::lock_guard lock(mutex);
		auto sample = reading;
		if (std::chrono::steady_clock::now() - updated > std::chrono::milliseconds(150)) {
			sample.valid_eyes = 0;
			sample.lens_spacing_mm = 0.0f;
		}
		return sample;
	}

private:
	void
	publish(const eye_fit_reading &value)
	{
		std::lock_guard lock(mutex);
		reading = value;
		updated = std::chrono::steady_clock::now();
	}

	std::atomic<bool> stopping{false};
	std::mutex mutex;
	eye_fit_reading reading{};
	std::chrono::steady_clock::time_point updated{};
	std::thread worker;
};

struct eye_setup_state
{
	eye_setup_mode mode = eye_setup_mode::none;
	eye_setup_phase phase = eye_setup_phase::ready;
	gaze_correction fit{};
	eye_fit_monitor fit_monitor;
	eye_fit_reading fit_reading{};
	bool compensate_lens_gaze = false;
	bool lens_capture_retry = false;
	std::optional<eye_fit_reading> held_lens_fit;
	std::optional<lens_fit_compensation> lens_compensation;
	std::array<lens_fit_sample, k_lens_fit_targets.size()> lens_targets{};
	size_t lens_target = 0;
	XrTime lens_target_started = 0;
	XrTime lens_last_sample = 0;
	XrTime lens_live_gaze_at = 0;
	float lens_live_yaw = 0.0f;
	float lens_live_pitch = 0.0f;
	std::vector<lens_fit_sample> lens_samples;
	XrTime first_frame = 0;
	XrTime last_sample = 0;
	XrTime last_report = 0;
	unsigned retries = 0;
	bool controls_released = false;
	bool primary_down = false;
	bool secondary_down = false;
	bool saved = false;
	bool done = false;
	bool cancelled = false;
	std::array<std::pair<size_t, size_t>, 2> clarity_targets{};
};

struct application
{
	loader_handle loader;
	xr_api xr;
	XrInstance instance = XR_NULL_HANDLE;
	XrSystemId system_id = XR_NULL_SYSTEM_ID;
	XrEnvironmentBlendMode blend_mode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	XrSession session = XR_NULL_HANDLE;
	XrSpace app_space = XR_NULL_HANDLE;
	XrSpace view_space = XR_NULL_HANDLE;
	XrSessionState session_state = XR_SESSION_STATE_UNKNOWN;
	bool session_running = false;
	bool exit_requested = false;
	bool submit_depth_layer = false;
	float target_fps = 0.0f;
	bool submit_passthrough = false;
	bool passthrough_only = false;
	bool test_gaze = false;
	bool test_generic_controller = false;
	//! --lens-images: one still image per eye, filling its field of view, instead of the scene.
	std::array<std::string, 2> lens_image_paths;
	std::vector<id<MTLTexture>> lens_textures;
	bool freeze_updates = false;
	bool have_frozen_views = false;
	std::vector<XrView> frozen_views;
	//! --bit-depth-image: a photo and shallow ramps, switching between an 8-bit and an FP16 source.
	std::string bit_depth_path;
	std::array<std::vector<id<MTLTexture>>, 2> bit_depth_textures; // [0]: 8-bit source, [1]: FP16
	bool bit_depth_fine = false;
	//! Size of the head-relative input panels (1 = full, 0 = hidden); 'p' in the terminal cycles it.
	float controller_panel_scale = 1.0f;
	controller_survey_capture controller_survey;
	diagnostic_scene survey_anchor;
	struct controller_pose_sample
	{
		XrSpaceLocation location{};
		XrSpaceVelocity velocity{};
		XrResult result = XR_SUCCESS;
		bool active = false;
	};
	std::array<std::array<controller_pose_sample, 2>, 2> controller_samples{};
	bool animate = false;
	bool gaze_calibrate = false;
	bool gaze_foveation = false;
	bool unity_rate_map = false;
	bool standard_foveation = false;
	bool standard_eye_foveation = false;
	int foveation_profile_index = 0;
	XrFoveationProfileFB standard_foveation_profile = XR_NULL_HANDLE;
	uint64_t standard_foveation_frame_count = 0;
	// --fb-foveation-sparse-check: every other frame changes the FB state and
	// re-submits the previously rendered images without rendering new ones.
	bool fb_sparse_check = false;
	XrFoveationProfileFB fb_sparse_alt_profile = XR_NULL_HANDLE;
	bool fb_sparse_have_image = false;
	uint64_t fb_sparse_frame = 0;
	uint32_t foveation_profile_revision = 1;
	terminal_input_state terminal_input;
	bool gaze_supported = false;
	bool last_foveation_gaze_valid = false;
	float last_foveation_yaw_deg = 0.0f;
	float last_foveation_pitch_deg = 0.0f;
	gaze_calibration_state gaze_calibration;
	eye_setup_state eye_setup;
	XrActionSet gaze_action_set = XR_NULL_HANDLE;
	XrAction gaze_action = XR_NULL_HANDLE;
	XrSpace gaze_space = XR_NULL_HANDLE;
	XrPath gaze_subaction_path = XR_NULL_PATH;
	uint64_t gaze_frame_count = 0;
	uint64_t gaze_valid_count = 0;
	XrActionSet controller_action_set = XR_NULL_HANDLE;
	XrAction controller_primary_action = XR_NULL_HANDLE;
	XrAction controller_secondary_action = XR_NULL_HANDLE;
	XrAction controller_trigger_action = XR_NULL_HANDLE;
	XrAction controller_squeeze_action = XR_NULL_HANDLE;
	XrAction controller_thumbstick_action = XR_NULL_HANDLE;
	XrAction controller_grip_action = XR_NULL_HANDLE;
	XrAction controller_grip_surface_action = XR_NULL_HANDLE;
	XrAction controller_aim_action = XR_NULL_HANDLE;
	std::array<XrPath, 2> controller_hand_paths = {XR_NULL_PATH, XR_NULL_PATH};
	uint64_t controller_frame_count = 0;
	std::array<XrSpace, 2> controller_grip_spaces = {XR_NULL_HANDLE, XR_NULL_HANDLE};
	std::array<XrSpace, 2> controller_aim_spaces = {XR_NULL_HANDLE, XR_NULL_HANDLE};
	std::array<std::array<XrSpaceLocationFlags, 2>, 2> controller_pose_flags = {};
	struct controller_input_state
	{
		std::array<bool, 5> active{};
		bool primary = false;
		bool secondary = false;
		float trigger = 0;
		float squeeze = 0;
		XrVector2f stick{};
	};
	std::array<controller_input_state, 2> controller_inputs{};
	XrPassthroughFB passthrough = XR_NULL_HANDLE;
	XrPassthroughLayerFB passthrough_layer = XR_NULL_HANDLE;
	id<MTLCommandQueue> command_queue = nil;
	MTLPixelFormat color_format = MTLPixelFormatInvalid;
	std::vector<XrViewConfigurationView> view_configuration;
	std::vector<XrView> views;
	std::vector<XrCompositionLayerProjectionView> projection_views;
	std::vector<XrCompositionLayerDepthInfoKHR> depth_infos;
	std::vector<view_swapchain> swapchains;
	metal_renderer renderer;
	diagnostic_scene scene;
	std::vector<instance_data> frame_instances;
};

static bool
has_extension(const xr_api &xr, const char *extension_name)
{
	uint32_t extension_count = 0;
	check_xr(xr.enumerate_instance_extension_properties(nullptr, 0, &extension_count, nullptr),
	         "xrEnumerateInstanceExtensionProperties(count)");
	std::vector<XrExtensionProperties> extensions(extension_count);
	for (XrExtensionProperties &extension : extensions) {
		xr_reset(extension, XR_TYPE_EXTENSION_PROPERTIES);
	}
	check_xr(
	    xr.enumerate_instance_extension_properties(nullptr, extension_count, &extension_count, extensions.data()),
	    "xrEnumerateInstanceExtensionProperties(list)");
	for (const XrExtensionProperties &extension : extensions) {
		if (strcmp(extension.extensionName, extension_name) == 0) {
			return true;
		}
	}
	return false;
}

static void
create_instance(application &app)
{
	if (!has_extension(app.xr, XR_KHR_METAL_ENABLE_EXTENSION_NAME)) {
		fatal("runtime does not expose XR_KHR_metal_enable");
	}
	if (app.submit_depth_layer && !has_extension(app.xr, XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME)) {
		fatal("runtime does not expose XR_KHR_composition_layer_depth");
	}
	if (app.submit_passthrough && !has_extension(app.xr, XR_FB_PASSTHROUGH_EXTENSION_NAME)) {
		fatal("runtime does not expose XR_FB_passthrough");
	}
	if (app.test_gaze && !has_extension(app.xr, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME)) {
		fatal("runtime does not expose XR_EXT_eye_gaze_interaction");
	}
	if (app.test_generic_controller && !has_extension(app.xr, XR_KHR_GENERIC_CONTROLLER_EXTENSION_NAME)) {
		fatal(
		    "runtime does not expose XR_KHR_generic_controller; configure Monado with "
		    "XRT_FEATURE_OPENXR_INTERACTION_KHR_GENERIC=ON");
	}
	if (app.standard_foveation) {
		if (!has_extension(app.xr, XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME)) {
			fatal("runtime does not expose XR_FB_swapchain_update_state");
		}
		if (!has_extension(app.xr, XR_FB_FOVEATION_EXTENSION_NAME)) {
			fatal("runtime does not expose XR_FB_foveation");
		}
		if (!has_extension(app.xr, XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME)) {
			fatal("runtime does not expose XR_FB_foveation_configuration");
		}
		if (!has_extension(app.xr, XR_MNDX_FOVEATION_METAL_EXTENSION_NAME)) {
			fatal("runtime does not expose XR_MNDX_foveation_metal");
		}
	}
	if (app.standard_eye_foveation && !has_extension(app.xr, XR_META_FOVEATION_EYE_TRACKED_EXTENSION_NAME)) {
		fatal("runtime does not expose XR_META_foveation_eye_tracked");
	}

	std::vector<const char *> extensions = {XR_KHR_METAL_ENABLE_EXTENSION_NAME};
	if (getenv("PSVR2_TEST_REFRESH_CYCLE") != nullptr || getenv("PSVR2_TEST_CALIBRATION_HZ") != nullptr) {
		if (!has_extension(app.xr, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) {
			fatal("refresh integration test requires XR_FB_display_refresh_rate");
		}
		extensions.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
	}
	if (app.submit_depth_layer) {
		extensions.push_back(XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME);
	}
	if (app.submit_passthrough) {
		extensions.push_back(XR_FB_PASSTHROUGH_EXTENSION_NAME);
	}
	if (app.test_gaze) {
		extensions.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
	}
	if (app.test_generic_controller) {
		extensions.push_back(XR_KHR_GENERIC_CONTROLLER_EXTENSION_NAME);
	}
	if (app.standard_foveation) {
		extensions.push_back(XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME);
		extensions.push_back(XR_FB_FOVEATION_EXTENSION_NAME);
		extensions.push_back(XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME);
		extensions.push_back(XR_MNDX_FOVEATION_METAL_EXTENSION_NAME);
	}
	if (app.standard_eye_foveation) {
		extensions.push_back(XR_META_FOVEATION_EYE_TRACKED_EXTENSION_NAME);
	}

	XrInstanceCreateInfo create_info = xr_struct<XrInstanceCreateInfo>(XR_TYPE_INSTANCE_CREATE_INFO);
	snprintf(create_info.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE, "%s", "PSVR2 OpenXR Test");
	create_info.applicationInfo.applicationVersion = 1;
	snprintf(create_info.applicationInfo.engineName, XR_MAX_ENGINE_NAME_SIZE, "%s", "Monado diagnostic");
	create_info.applicationInfo.engineVersion = 1;
	create_info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
	create_info.enabledExtensionCount = (uint32_t)extensions.size();
	create_info.enabledExtensionNames = extensions.data();
	check_xr(app.xr.create_instance(&create_info, &app.instance), "xrCreateInstance");
	load_instance_xr_functions(app.xr, app.instance);
	if (getenv("PSVR2_TEST_REFRESH_CYCLE") != nullptr || getenv("PSVR2_TEST_CALIBRATION_HZ") != nullptr) {
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrEnumerateDisplayRefreshRatesFB",
		             &app.xr.enumerate_refresh);
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrGetDisplayRefreshRateFB",
		             &app.xr.get_refresh);
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrRequestDisplayRefreshRateFB",
		             &app.xr.request_refresh);
	}
	if (app.standard_foveation) {
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrCreateFoveationProfileFB",
		             &app.xr.create_foveation_profile_fb);
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrDestroyFoveationProfileFB",
		             &app.xr.destroy_foveation_profile_fb);
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrUpdateSwapchainFB",
		             &app.xr.update_swapchain_fb);
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrGetFoveationMetalStateMNDX",
		             &app.xr.get_foveation_metal_state_mndx);
	}
	if (app.standard_eye_foveation) {
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrGetFoveationEyeTrackedStateMETA",
		             &app.xr.get_foveation_eye_tracked_state_meta);
	}
	if (app.submit_passthrough) {
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrCreatePassthroughFB",
		             &app.xr.create_passthrough);
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrDestroyPassthroughFB",
		             &app.xr.destroy_passthrough);
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrPassthroughStartFB",
		             &app.xr.passthrough_start);
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrCreatePassthroughLayerFB",
		             &app.xr.create_passthrough_layer);
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrDestroyPassthroughLayerFB",
		             &app.xr.destroy_passthrough_layer);
		load_xr_proc(app.xr.get_instance_proc_addr, app.instance, "xrPassthroughLayerResumeFB",
		             &app.xr.passthrough_layer_resume);
	}

	XrInstanceProperties instance_properties = xr_struct<XrInstanceProperties>(XR_TYPE_INSTANCE_PROPERTIES);
	check_xr(app.xr.get_instance_properties(app.instance, &instance_properties), "xrGetInstanceProperties");
	fprintf(stderr, "psvr2-openxr-test: runtime %s %u.%u.%u\n", instance_properties.runtimeName,
	        XR_VERSION_MAJOR(instance_properties.runtimeVersion),
	        XR_VERSION_MINOR(instance_properties.runtimeVersion),
	        XR_VERSION_PATCH(instance_properties.runtimeVersion));
}

static const char *
blend_mode_name(XrEnvironmentBlendMode mode)
{
	switch (mode) {
	case XR_ENVIRONMENT_BLEND_MODE_OPAQUE: return "Opaque";
	case XR_ENVIRONMENT_BLEND_MODE_ADDITIVE: return "Additive";
	case XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND: return "AlphaBlend";
	default: return "Unknown";
	}
}

static void
validate_blend_mode(application &app)
{
	uint32_t count = 0;
	check_xr(app.xr.enumerate_environment_blend_modes(
	             app.instance, app.system_id, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &count, nullptr),
	         "xrEnumerateEnvironmentBlendModes(count)");
	std::vector<XrEnvironmentBlendMode> modes(count);
	check_xr(app.xr.enumerate_environment_blend_modes(app.instance, app.system_id,
	                                                  XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, count, &count,
	                                                  modes.data()),
	         "xrEnumerateEnvironmentBlendModes");
	bool supported = false;
	fprintf(stderr, "psvr2-openxr-test: supported environment blend modes:");
	for (uint32_t i = 0; i < count; ++i) {
		fprintf(stderr, " %s", blend_mode_name(modes[i]));
		supported |= modes[i] == app.blend_mode;
	}
	fprintf(stderr, "\npsvr2-openxr-test: requested environment blend mode %s\n", blend_mode_name(app.blend_mode));
	if (!supported) {
		fatal("requested environment blend mode is not supported by this runtime for primary stereo");
	}
}

static void
create_system_and_session(application &app)
{
	XrSystemGetInfo system_info = xr_struct<XrSystemGetInfo>(XR_TYPE_SYSTEM_GET_INFO);
	system_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	check_xr(app.xr.get_system(app.instance, &system_info, &app.system_id), "xrGetSystem");
	validate_blend_mode(app);

	XrSystemEyeGazeInteractionPropertiesEXT gaze_properties =
	    xr_struct<XrSystemEyeGazeInteractionPropertiesEXT>(XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT);
	XrSystemFoveationEyeTrackedPropertiesMETA eye_foveation_properties =
	    xr_struct<XrSystemFoveationEyeTrackedPropertiesMETA>(XR_TYPE_SYSTEM_FOVEATION_EYE_TRACKED_PROPERTIES_META);
	XrSystemPassthroughPropertiesFB passthrough_properties =
	    xr_struct<XrSystemPassthroughPropertiesFB>(XR_TYPE_SYSTEM_PASSTHROUGH_PROPERTIES_FB);
	XrSystemProperties properties = xr_struct<XrSystemProperties>(XR_TYPE_SYSTEM_PROPERTIES);
	if (app.standard_eye_foveation) {
		properties.next = &eye_foveation_properties;
		eye_foveation_properties.next = app.test_gaze ? &gaze_properties : nullptr;
	} else if (app.test_gaze) {
		properties.next = &gaze_properties;
	}
	if (app.submit_passthrough) {
		passthrough_properties.next = properties.next;
		properties.next = &passthrough_properties;
	}
	check_xr(app.xr.get_system_properties(app.instance, app.system_id, &properties), "xrGetSystemProperties");
	fprintf(stderr, "psvr2-openxr-test: system %s\n", properties.systemName);
	if (app.eye_setup.mode != eye_setup_mode::none && strstr(properties.systemName, "PS VR2") == nullptr) {
		fatal("Eye setup requires the PS VR2 to be the active OpenXR headset.");
	}
	if (app.submit_passthrough && passthrough_properties.supportsPassthrough != XR_TRUE) {
		fatal(
		    "runtime system has no passthrough camera support; check the selected HMD and enable the PS VR2 "
		    "driver/camera streams");
	}
	if (app.test_gaze) {
		app.gaze_supported = gaze_properties.supportsEyeGazeInteraction == XR_TRUE;
		fprintf(stderr, "psvr2-openxr-test: eye gaze interaction %s\n",
		        app.gaze_supported ? "supported" : "NOT supported");
		if (!app.gaze_supported) {
			fatal("runtime system does not report eye gaze interaction support");
		}
	}
	if (app.standard_eye_foveation) {
		fprintf(stderr,
		        "psvr2-openxr-test: META eye-tracked foveation %s (without XR_EXT_eye_gaze_interaction)\n",
		        eye_foveation_properties.supportsFoveationEyeTracked ? "supported" : "NOT supported");
		if (!eye_foveation_properties.supportsFoveationEyeTracked) {
			fatal("runtime system does not report META eye-tracked foveation support");
		}
	}

	XrGraphicsRequirementsMetalKHR requirements =
	    xr_struct<XrGraphicsRequirementsMetalKHR>(XR_TYPE_GRAPHICS_REQUIREMENTS_METAL_KHR);
	check_xr(app.xr.get_metal_graphics_requirements(app.instance, app.system_id, &requirements),
	         "xrGetMetalGraphicsRequirementsKHR");
	id<MTLDevice> device = (__bridge id<MTLDevice>)requirements.metalDevice;
	if (device == nil) {
		fatal("runtime returned a nil Metal device");
	}
	if ((app.gaze_foveation || app.standard_foveation || app.unity_rate_map) &&
	    ![device supportsRasterizationRateMapWithLayerCount:1]) {
		fatal("Metal device does not support variable rasterization rate maps");
	}
	app.command_queue = [device newCommandQueue];
	if (app.command_queue == nil) {
		fatal("could not create Metal command queue");
	}

	XrGraphicsBindingMetalKHR graphics_binding =
	    xr_struct<XrGraphicsBindingMetalKHR>(XR_TYPE_GRAPHICS_BINDING_METAL_KHR);
	graphics_binding.commandQueue = (__bridge void *)app.command_queue;
	XrSessionCreateInfo session_info = xr_struct<XrSessionCreateInfo>(XR_TYPE_SESSION_CREATE_INFO);
	session_info.next = &graphics_binding;
	session_info.systemId = app.system_id;
	check_xr(app.xr.create_session(app.instance, &session_info, &app.session), "xrCreateSession");

	XrReferenceSpaceCreateInfo local_space_info =
	    xr_struct<XrReferenceSpaceCreateInfo>(XR_TYPE_REFERENCE_SPACE_CREATE_INFO);
	local_space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
	local_space_info.poseInReferenceSpace.orientation.w = 1.0f;
	check_xr(app.xr.create_reference_space(app.session, &local_space_info, &app.app_space),
	         "xrCreateReferenceSpace(LOCAL)");

	XrReferenceSpaceCreateInfo view_space_info =
	    xr_struct<XrReferenceSpaceCreateInfo>(XR_TYPE_REFERENCE_SPACE_CREATE_INFO);
	view_space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
	view_space_info.poseInReferenceSpace.orientation.w = 1.0f;
	check_xr(app.xr.create_reference_space(app.session, &view_space_info, &app.view_space),
	         "xrCreateReferenceSpace(VIEW)");
}

static bool
read_existing_gaze_calibration(gaze_calibration_state &state);

static void
create_gaze_resources(application &app)
{
	if (!app.test_gaze) {
		return;
	}

	check_xr(app.xr.string_to_path(app.instance, "/user/eyes_ext", &app.gaze_subaction_path),
	         "xrStringToPath(/user/eyes_ext)");

	XrActionSetCreateInfo set_info = xr_struct<XrActionSetCreateInfo>(XR_TYPE_ACTION_SET_CREATE_INFO);
	snprintf(set_info.actionSetName, XR_MAX_ACTION_SET_NAME_SIZE, "%s", "gaze");
	snprintf(set_info.localizedActionSetName, XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE, "%s", "Eye gaze");
	set_info.priority = 0;
	check_xr(app.xr.create_action_set(app.instance, &set_info, &app.gaze_action_set), "xrCreateActionSet(gaze)");

	XrActionCreateInfo action_info = xr_struct<XrActionCreateInfo>(XR_TYPE_ACTION_CREATE_INFO);
	action_info.actionType = XR_ACTION_TYPE_POSE_INPUT;
	snprintf(action_info.actionName, XR_MAX_ACTION_NAME_SIZE, "%s", "gaze_pose");
	snprintf(action_info.localizedActionName, XR_MAX_LOCALIZED_ACTION_NAME_SIZE, "%s", "Gaze pose");
	action_info.countSubactionPaths = 1;
	action_info.subactionPaths = &app.gaze_subaction_path;
	check_xr(app.xr.create_action(app.gaze_action_set, &action_info, &app.gaze_action), "xrCreateAction(gaze)");

	XrPath interaction_profile = XR_NULL_PATH;
	XrPath gaze_binding_path = XR_NULL_PATH;
	check_xr(
	    app.xr.string_to_path(app.instance, "/interaction_profiles/ext/eye_gaze_interaction", &interaction_profile),
	    "xrStringToPath(eye gaze profile)");
	check_xr(app.xr.string_to_path(app.instance, "/user/eyes_ext/input/gaze_ext/pose", &gaze_binding_path),
	         "xrStringToPath(gaze pose binding)");

	XrActionSuggestedBinding binding{app.gaze_action, gaze_binding_path};
	XrInteractionProfileSuggestedBinding suggested =
	    xr_struct<XrInteractionProfileSuggestedBinding>(XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING);
	suggested.interactionProfile = interaction_profile;
	suggested.countSuggestedBindings = 1;
	suggested.suggestedBindings = &binding;
	check_xr(app.xr.suggest_interaction_profile_bindings(app.instance, &suggested),
	         "xrSuggestInteractionProfileBindings(eye gaze)");

	XrActionSpaceCreateInfo space_info = xr_struct<XrActionSpaceCreateInfo>(XR_TYPE_ACTION_SPACE_CREATE_INFO);
	space_info.action = app.gaze_action;
	space_info.subactionPath = app.gaze_subaction_path;
	space_info.poseInActionSpace.orientation.w = 1.0f;
	check_xr(app.xr.create_action_space(app.session, &space_info, &app.gaze_space), "xrCreateActionSpace(gaze)");

	if (app.gaze_calibrate) {
		(void)read_existing_gaze_calibration(app.gaze_calibration);
		fprintf(stderr,
		        "psvr2-openxr-test: gaze calibration mode: follow each target with your eyes; "
		        "blue=settle, green=capture\n");
		if (app.gaze_calibration.prior_loaded) {
			fprintf(stderr,
			        "psvr2-openxr-test: existing user calibration will be refined "
			        "(yaw %.5fx %+0.3f deg, pitch %.5fx %+0.3f deg)\n",
			        app.gaze_calibration.prior_yaw_gain, app.gaze_calibration.prior_yaw_offset_deg,
			        app.gaze_calibration.prior_pitch_gain, app.gaze_calibration.prior_pitch_offset_deg);
		}
		fprintf(stderr,
		        "psvr2-openxr-test: calibration assumes PSVR2_GAZE_* environment overrides are unset\n");
	} else if (app.eye_setup.mode == eye_setup_mode::none) {
		fprintf(stderr,
		        "psvr2-openxr-test: gaze action ready; marker is bright yellow at 2 m along the reported gaze "
		        "ray\n");
	}
}


static XrAction
create_controller_action(application &app, const char *name, const char *localized_name, XrActionType type)
{
	XrActionCreateInfo action_info = xr_struct<XrActionCreateInfo>(XR_TYPE_ACTION_CREATE_INFO);
	action_info.actionType = type;
	snprintf(action_info.actionName, XR_MAX_ACTION_NAME_SIZE, "%s", name);
	snprintf(action_info.localizedActionName, XR_MAX_LOCALIZED_ACTION_NAME_SIZE, "%s", localized_name);
	action_info.countSubactionPaths = (uint32_t)app.controller_hand_paths.size();
	action_info.subactionPaths = app.controller_hand_paths.data();

	XrAction action = XR_NULL_HANDLE;
	check_xr(app.xr.create_action(app.controller_action_set, &action_info, &action),
	         "xrCreateAction(generic controller)");
	return action;
}

static void
create_generic_controller_resources(application &app)
{
	if (!app.test_generic_controller) {
		return;
	}

	check_xr(app.xr.string_to_path(app.instance, "/user/hand/left", &app.controller_hand_paths[0]),
	         "xrStringToPath(/user/hand/left)");
	check_xr(app.xr.string_to_path(app.instance, "/user/hand/right", &app.controller_hand_paths[1]),
	         "xrStringToPath(/user/hand/right)");

	XrActionSetCreateInfo set_info = xr_struct<XrActionSetCreateInfo>(XR_TYPE_ACTION_SET_CREATE_INFO);
	snprintf(set_info.actionSetName, XR_MAX_ACTION_SET_NAME_SIZE, "%s", "generic_controller");
	snprintf(set_info.localizedActionSetName, XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE, "%s", "Generic controller");
	set_info.priority = 0;
	check_xr(app.xr.create_action_set(app.instance, &set_info, &app.controller_action_set),
	         "xrCreateActionSet(generic controller)");

	app.controller_primary_action =
	    create_controller_action(app, "primary", "Primary", XR_ACTION_TYPE_BOOLEAN_INPUT);
	app.controller_secondary_action =
	    create_controller_action(app, "secondary", "Secondary", XR_ACTION_TYPE_BOOLEAN_INPUT);
	app.controller_trigger_action = create_controller_action(app, "trigger", "Trigger", XR_ACTION_TYPE_FLOAT_INPUT);
	app.controller_squeeze_action = create_controller_action(app, "squeeze", "Squeeze", XR_ACTION_TYPE_FLOAT_INPUT);
	app.controller_thumbstick_action =
	    create_controller_action(app, "thumbstick", "Thumbstick", XR_ACTION_TYPE_VECTOR2F_INPUT);
	app.controller_grip_action = create_controller_action(app, "grip_pose", "Grip pose", XR_ACTION_TYPE_POSE_INPUT);
	app.controller_grip_surface_action =
	    create_controller_action(app, "grip_surface", "Grip surface pose", XR_ACTION_TYPE_POSE_INPUT);
	app.controller_aim_action = create_controller_action(app, "aim_pose", "Aim pose", XR_ACTION_TYPE_POSE_INPUT);

	XrPath generic_profile = XR_NULL_PATH;
	check_xr(app.xr.string_to_path(app.instance, "/interaction_profiles/khr/generic_controller", &generic_profile),
	         "xrStringToPath(generic controller profile)");

	struct binding_path
	{
		XrAction action;
		const char *suffix;
	};
	const std::array<binding_path, 8> action_paths = {{
	    {app.controller_primary_action, "/input/primary/click"},
	    {app.controller_secondary_action, "/input/secondary/click"},
	    {app.controller_trigger_action, "/input/trigger/value"},
	    {app.controller_squeeze_action, "/input/squeeze/value"},
	    {app.controller_thumbstick_action, "/input/thumbstick"},
	    {app.controller_grip_action, "/input/grip/pose"},
	    {app.controller_grip_surface_action, "/input/grip_surface/pose"},
	    {app.controller_aim_action, "/input/aim/pose"},
	}};

	std::vector<XrActionSuggestedBinding> bindings;
	bindings.reserve(action_paths.size() * app.controller_hand_paths.size());
	for (const char *hand : {"/user/hand/left", "/user/hand/right"}) {
		for (const binding_path &entry : action_paths) {
			std::string path = std::string(hand) + entry.suffix;
			XrPath xr_path = XR_NULL_PATH;
			check_xr(app.xr.string_to_path(app.instance, path.c_str(), &xr_path),
			         "xrStringToPath(generic controller binding)");
			bindings.push_back({entry.action, xr_path});
		}
	}

	XrInteractionProfileSuggestedBinding suggested =
	    xr_struct<XrInteractionProfileSuggestedBinding>(XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING);
	suggested.interactionProfile = generic_profile;
	suggested.countSuggestedBindings = (uint32_t)bindings.size();
	suggested.suggestedBindings = bindings.data();
	check_xr(app.xr.suggest_interaction_profile_bindings(app.instance, &suggested),
	         "xrSuggestInteractionProfileBindings(generic controller)");

	for (size_t hand = 0; hand < app.controller_hand_paths.size(); ++hand) {
		XrActionSpaceCreateInfo space_info =
		    xr_struct<XrActionSpaceCreateInfo>(XR_TYPE_ACTION_SPACE_CREATE_INFO);
		space_info.subactionPath = app.controller_hand_paths[hand];
		space_info.poseInActionSpace.orientation.w = 1.0f;
		space_info.action = app.controller_grip_action;
		check_xr(app.xr.create_action_space(app.session, &space_info, &app.controller_grip_spaces[hand]),
		         "xrCreateActionSpace(controller grip)");
		space_info.action = app.controller_aim_action;
		check_xr(app.xr.create_action_space(app.session, &space_info, &app.controller_aim_spaces[hand]),
		         "xrCreateActionSpace(controller aim)");
	}
	fprintf(stderr,
	        "psvr2-openxr-test: controller visuals: left cyan, right orange; "
	        "grip cubes and 0.4 m aim rays; grey means valid but untracked; invalid poses hidden\n");

	fprintf(stderr,
	        "psvr2-openxr-test: XR_KHR_generic_controller actions ready; "
	        "press face buttons, L1/R1, triggers and move/click sticks\n");
}

static void
attach_action_sets(application &app)
{
	std::array<XrActionSet, 2> action_sets = {};
	uint32_t count = 0;
	if (app.gaze_action_set != XR_NULL_HANDLE) {
		action_sets[count++] = app.gaze_action_set;
	}
	if (app.controller_action_set != XR_NULL_HANDLE) {
		action_sets[count++] = app.controller_action_set;
	}
	if (count == 0) {
		return;
	}

	XrSessionActionSetsAttachInfo attach_info =
	    xr_struct<XrSessionActionSetsAttachInfo>(XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO);
	attach_info.countActionSets = count;
	attach_info.actionSets = action_sets.data();
	check_xr(app.xr.attach_session_action_sets(app.session, &attach_info), "xrAttachSessionActionSets");
	fprintf(stderr, "psvr2-openxr-test: attached %u OpenXR action set%s%s%s\n", count, count == 1 ? "" : "s",
	        app.gaze_action_set != XR_NULL_HANDLE ? " [gaze]" : "",
	        app.controller_action_set != XR_NULL_HANDLE ? " [controller]" : "");
}

static std::string
xr_path_string(application &app, XrPath path)
{
	if (path == XR_NULL_PATH) {
		return "(none)";
	}

	uint32_t count = 0;
	XrResult result = app.xr.path_to_string(app.instance, path, 0, &count, nullptr);
	if (XR_FAILED(result) || count == 0) {
		return "(unavailable)";
	}
	std::vector<char> buffer(count);
	result = app.xr.path_to_string(app.instance, path, count, &count, buffer.data());
	if (XR_FAILED(result)) {
		return "(unavailable)";
	}
	return std::string(buffer.data());
}


static XrResult
sync_diagnostic_actions(application &app)
{
	std::array<XrActiveActionSet, 2> active_sets{};
	uint32_t count = 0;
	if (app.controller_action_set != XR_NULL_HANDLE)
		active_sets[count++] = {app.controller_action_set, XR_NULL_PATH};
	if (app.gaze_action_set != XR_NULL_HANDLE)
		active_sets[count++] = {app.gaze_action_set, XR_NULL_PATH};
	XrActionsSyncInfo info = xr_struct<XrActionsSyncInfo>(XR_TYPE_ACTIONS_SYNC_INFO);
	info.countActiveActionSets = count;
	info.activeActionSets = active_sets.data();
	return app.xr.sync_actions(app.session, &info);
}

static void
poll_generic_controller(application &app)
{
	if (!app.test_generic_controller || app.controller_action_set == XR_NULL_HANDLE) {
		return;
	}

	app.controller_inputs = {};
	if (XR_FAILED(sync_diagnostic_actions(app))) {
		return;
	}

	app.controller_frame_count++;
	const bool periodic = (app.controller_frame_count % 120) == 1;

	for (size_t hand_index = 0; hand_index < app.controller_hand_paths.size(); ++hand_index) {
		const XrPath hand_path = app.controller_hand_paths[hand_index];
		const char *hand_name = hand_index == 0 ? "left" : "right";

		XrActionStateGetInfo get_info = xr_struct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
		get_info.subactionPath = hand_path;

		XrActionStateBoolean primary = xr_struct<XrActionStateBoolean>(XR_TYPE_ACTION_STATE_BOOLEAN);
		get_info.action = app.controller_primary_action;
		check_xr(app.xr.get_action_state_boolean(app.session, &get_info, &primary),
		         "xrGetActionStateBoolean(primary)");
		if (app.controller_survey.directory.empty() && primary.isActive && primary.currentState &&
		    primary.changedSinceLastSync) {
			app.freeze_updates = !app.freeze_updates;
			fprintf(stderr, "psvr2-openxr-test: client updates %s (%s controller primary)\n",
			        app.freeze_updates ? "FROZEN (resubmitting last frame)" : "RESUMED", hand_name);
		}

		XrActionStateBoolean secondary = xr_struct<XrActionStateBoolean>(XR_TYPE_ACTION_STATE_BOOLEAN);
		get_info.action = app.controller_secondary_action;
		check_xr(app.xr.get_action_state_boolean(app.session, &get_info, &secondary),
		         "xrGetActionStateBoolean(secondary)");

		XrActionStateFloat trigger = xr_struct<XrActionStateFloat>(XR_TYPE_ACTION_STATE_FLOAT);
		get_info.action = app.controller_trigger_action;
		check_xr(app.xr.get_action_state_float(app.session, &get_info, &trigger),
		         "xrGetActionStateFloat(trigger)");

		XrActionStateFloat squeeze = xr_struct<XrActionStateFloat>(XR_TYPE_ACTION_STATE_FLOAT);
		get_info.action = app.controller_squeeze_action;
		check_xr(app.xr.get_action_state_float(app.session, &get_info, &squeeze),
		         "xrGetActionStateFloat(squeeze)");

		XrActionStateVector2f thumbstick = xr_struct<XrActionStateVector2f>(XR_TYPE_ACTION_STATE_VECTOR2F);
		get_info.action = app.controller_thumbstick_action;
		check_xr(app.xr.get_action_state_vector2f(app.session, &get_info, &thumbstick),
		         "xrGetActionStateVector2f(thumbstick)");

		XrActionStatePose grip = xr_struct<XrActionStatePose>(XR_TYPE_ACTION_STATE_POSE);
		get_info.action = app.controller_grip_action;
		check_xr(app.xr.get_action_state_pose(app.session, &get_info, &grip), "xrGetActionStatePose(grip)");

		XrActionStatePose grip_surface = xr_struct<XrActionStatePose>(XR_TYPE_ACTION_STATE_POSE);
		get_info.action = app.controller_grip_surface_action;
		check_xr(app.xr.get_action_state_pose(app.session, &get_info, &grip_surface),
		         "xrGetActionStatePose(grip_surface)");

		XrActionStatePose aim = xr_struct<XrActionStatePose>(XR_TYPE_ACTION_STATE_POSE);
		get_info.action = app.controller_aim_action;
		check_xr(app.xr.get_action_state_pose(app.session, &get_info, &aim), "xrGetActionStatePose(aim)");

		app.controller_inputs[hand_index] = {{primary.isActive == XR_TRUE, secondary.isActive == XR_TRUE,
		                                      trigger.isActive == XR_TRUE, squeeze.isActive == XR_TRUE,
		                                      thumbstick.isActive == XR_TRUE},
		                                     primary.isActive && primary.currentState,
		                                     secondary.isActive && secondary.currentState,
		                                     trigger.isActive ? trigger.currentState : 0.0f,
		                                     squeeze.isActive ? squeeze.currentState : 0.0f,
		                                     thumbstick.isActive ? thumbstick.currentState : XrVector2f{}};

		const bool changed = primary.changedSinceLastSync || secondary.changedSinceLastSync ||
		                     trigger.changedSinceLastSync || squeeze.changedSinceLastSync ||
		                     thumbstick.changedSinceLastSync;

		if (periodic || changed) {
			XrInteractionProfileState profile_state =
			    xr_struct<XrInteractionProfileState>(XR_TYPE_INTERACTION_PROFILE_STATE);
			check_xr(app.xr.get_current_interaction_profile(app.session, hand_path, &profile_state),
			         "xrGetCurrentInteractionProfile");
			std::string profile = xr_path_string(app, profile_state.interactionProfile);

			fprintf(stderr,
			        "psvr2-openxr-test: generic %s profile=%s active=%d "
			        "primary=%d secondary=%d trigger=%.3f squeeze=%.3f "
			        "stick=(%.3f,%.3f) poses[g=%d gs=%d a=%d]\n",
			        hand_name, profile.c_str(),
			        (int)(primary.isActive || secondary.isActive || trigger.isActive || squeeze.isActive ||
			              thumbstick.isActive || grip.isActive || grip_surface.isActive || aim.isActive),
			        primary.currentState ? 1 : 0, secondary.currentState ? 1 : 0, trigger.currentState,
			        squeeze.currentState, thumbstick.currentState.x, thumbstick.currentState.y,
			        grip.isActive ? 1 : 0, grip_surface.isActive ? 1 : 0, aim.isActive ? 1 : 0);
		}
	}
}

static void
create_passthrough_resources(application &app)
{
	if (!app.submit_passthrough) {
		return;
	}

	XrPassthroughCreateInfoFB passthrough_info =
	    xr_struct<XrPassthroughCreateInfoFB>(XR_TYPE_PASSTHROUGH_CREATE_INFO_FB);
	check_xr(app.xr.create_passthrough(app.session, &passthrough_info, &app.passthrough), "xrCreatePassthroughFB");
	check_xr(app.xr.passthrough_start(app.passthrough), "xrPassthroughStartFB");

	XrPassthroughLayerCreateInfoFB layer_info =
	    xr_struct<XrPassthroughLayerCreateInfoFB>(XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB);
	layer_info.passthrough = app.passthrough;
	layer_info.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
	check_xr(app.xr.create_passthrough_layer(app.session, &layer_info, &app.passthrough_layer),
	         "xrCreatePassthroughLayerFB");
	check_xr(app.xr.passthrough_layer_resume(app.passthrough_layer), "xrPassthroughLayerResumeFB");

	fprintf(stderr, "psvr2-openxr-test: XR_FB_passthrough running%s\n",
	        app.passthrough_only ? " (camera only)" : " behind diagnostic scene");
}

static MTLPixelFormat
choose_swapchain_format(application &app)
{
	uint32_t format_count = 0;
	check_xr(app.xr.enumerate_swapchain_formats(app.session, 0, &format_count, nullptr),
	         "xrEnumerateSwapchainFormats(count)");
	std::vector<int64_t> formats(format_count);
	check_xr(app.xr.enumerate_swapchain_formats(app.session, format_count, &format_count, formats.data()),
	         "xrEnumerateSwapchainFormats(list)");

	if (!app.bit_depth_path.empty()) {
		if (std::find(formats.begin(), formats.end(), (int64_t)MTLPixelFormatRGBA16Float) == formats.end())
			fatal("runtime did not expose RGBA16Float: set XRT_MACOS_10BIT=1 for this client too");
		return MTLPixelFormatRGBA16Float;
	}

	const std::array<MTLPixelFormat, 4> preferred = {
	    MTLPixelFormatBGRA8Unorm,
	    MTLPixelFormatRGBA8Unorm,
	    MTLPixelFormatBGRA8Unorm_sRGB,
	    MTLPixelFormatRGBA8Unorm_sRGB,
	};
	for (MTLPixelFormat candidate : preferred) {
		if (std::find(formats.begin(), formats.end(), (int64_t)candidate) != formats.end()) {
			return candidate;
		}
	}
	fatal("runtime did not expose a supported 8-bit Metal swapchain format");
}

static MTLPixelFormat
choose_depth_swapchain_format(application &app)
{
	uint32_t format_count = 0;
	check_xr(app.xr.enumerate_swapchain_formats(app.session, 0, &format_count, nullptr),
	         "xrEnumerateSwapchainFormats(depth count)");
	std::vector<int64_t> formats(format_count);
	check_xr(app.xr.enumerate_swapchain_formats(app.session, format_count, &format_count, formats.data()),
	         "xrEnumerateSwapchainFormats(depth list)");

	if (std::find(formats.begin(), formats.end(), (int64_t)MTLPixelFormatDepth32Float) != formats.end()) {
		return MTLPixelFormatDepth32Float;
	}
	fatal("runtime did not expose MTLPixelFormatDepth32Float for an OpenXR depth swapchain");
}

static void
create_swapchains(application &app)
{
	uint32_t view_count = 0;
	check_xr(app.xr.enumerate_view_configuration_views(
	             app.instance, app.system_id, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &view_count, nullptr),
	         "xrEnumerateViewConfigurationViews(count)");
	if (view_count != 2) {
		fatal("diagnostic application currently requires PRIMARY_STEREO with two views");
	}
	app.view_configuration.resize(view_count);
	for (XrViewConfigurationView &view : app.view_configuration) {
		xr_reset(view, XR_TYPE_VIEW_CONFIGURATION_VIEW);
	}
	check_xr(app.xr.enumerate_view_configuration_views(app.instance, app.system_id,
	                                                   XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, view_count,
	                                                   &view_count, app.view_configuration.data()),
	         "xrEnumerateViewConfigurationViews(list)");

	app.color_format = choose_swapchain_format(app);
	app.swapchains.resize(view_count);
	id<MTLDevice> device = [app.command_queue device];
	for (uint32_t i = 0; i < view_count; ++i) {
		view_swapchain &swapchain = app.swapchains[i];
		swapchain.width = app.view_configuration[i].recommendedImageRectWidth;
		swapchain.height = app.view_configuration[i].recommendedImageRectHeight;

		if (app.unity_rate_map) {
			const struct u_foveation_profile unity = {"unity", 1.0f, 1.0f, 1.0f, 0.1f, 0.2f};
			struct m_metal_foveation_map map = {};
			if (!m_metal_foveation_map_build((void *)device, swapchain.width, swapchain.height, 8, 8,
			                                 &unity, &map)) {
				fatal("could not create all-1.0 Metal rate map");
			}
			for (uint32_t sample = 0; sample < map.sample_count; ++sample) {
				if (map.horizontal_rates[sample] != 1.0f || map.vertical_rates[sample] != 1.0f) {
					fatal("unity rate map contains a non-1.0 rate");
				}
			}
			// Identity coordinates allow ordinary submission without reconstruction.
			for (uint32_t boundary = 0; boundary < M_METAL_FOVEATION_BOUNDARY_COUNT; ++boundary) {
				const float expected = (float)boundary / (M_METAL_FOVEATION_BOUNDARY_COUNT - 1);
				if (fabsf(map.x[boundary] - expected) > 0.00001f ||
				    fabsf(map.y[boundary] - expected) > 0.00001f) {
					fatal("all-1.0 Metal rate map is not an identity mapping");
				}
			}
			fprintf(stderr,
			        "psvr2-openxr-test: unity rate map eye=%u grid=%ux%u rates=1.0 "
			        "logical=%ux%u physical=%zux%zu identity verified; no resolve\n",
			        i, map.sample_count, map.sample_count, swapchain.width, swapchain.height,
			        map.physical_width, map.physical_height);
			// Own the map until cleanup, using the existing app-owned map lifetime.
			swapchain.foveation_rate_map = (id<MTLRasterizationRateMap>)map.rate_map;
		}

		XrSwapchainCreateInfoFoveationFB foveation_create_info =
		    xr_struct<XrSwapchainCreateInfoFoveationFB>(XR_TYPE_SWAPCHAIN_CREATE_INFO_FOVEATION_FB);
		foveation_create_info.flags = 0;

		XrSwapchainCreateInfo create_info = xr_struct<XrSwapchainCreateInfo>(XR_TYPE_SWAPCHAIN_CREATE_INFO);
		if (app.standard_foveation) {
			create_info.next = &foveation_create_info;
		}
		create_info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
		create_info.format = (int64_t)app.color_format;
		create_info.sampleCount = 1;
		create_info.width = swapchain.width;
		create_info.height = swapchain.height;
		create_info.faceCount = 1;
		create_info.arraySize = 1;
		create_info.mipCount = 1;
		check_xr(app.xr.create_swapchain(app.session, &create_info, &swapchain.handle), "xrCreateSwapchain");

		uint32_t image_count = 0;
		check_xr(app.xr.enumerate_swapchain_images(swapchain.handle, 0, &image_count, nullptr),
		         "xrEnumerateSwapchainImages(count)");
		swapchain.images.resize(image_count);
		for (XrSwapchainImageMetalKHR &image : swapchain.images) {
			xr_reset(image, XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR);
		}
		check_xr(app.xr.enumerate_swapchain_images(
		             swapchain.handle, image_count, &image_count,
		             reinterpret_cast<XrSwapchainImageBaseHeader *>(swapchain.images.data())),
		         "xrEnumerateSwapchainImages(list)");

		if (app.submit_depth_layer) {
			XrSwapchainCreateInfo depth_create_info =
			    xr_struct<XrSwapchainCreateInfo>(XR_TYPE_SWAPCHAIN_CREATE_INFO);
			depth_create_info.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
			depth_create_info.format = (int64_t)choose_depth_swapchain_format(app);
			depth_create_info.sampleCount = 1;
			depth_create_info.width = swapchain.width;
			depth_create_info.height = swapchain.height;
			depth_create_info.faceCount = 1;
			depth_create_info.arraySize = 1;
			depth_create_info.mipCount = 1;
			check_xr(app.xr.create_swapchain(app.session, &depth_create_info, &swapchain.depth_handle),
			         "xrCreateSwapchain(depth)");

			uint32_t depth_image_count = 0;
			check_xr(
			    app.xr.enumerate_swapchain_images(swapchain.depth_handle, 0, &depth_image_count, nullptr),
			    "xrEnumerateSwapchainImages(depth count)");
			swapchain.depth_images.resize(depth_image_count);
			for (XrSwapchainImageMetalKHR &image : swapchain.depth_images) {
				xr_reset(image, XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR);
			}
			check_xr(app.xr.enumerate_swapchain_images(
			             swapchain.depth_handle, depth_image_count, &depth_image_count,
			             reinterpret_cast<XrSwapchainImageBaseHeader *>(swapchain.depth_images.data())),
			         "xrEnumerateSwapchainImages(depth list)");
		} else {
			MTLTextureDescriptor *depth_descriptor =
			    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
			                                                       width:swapchain.width
			                                                      height:swapchain.height
			                                                   mipmapped:NO];
			depth_descriptor.usage = MTLTextureUsageRenderTarget;
			depth_descriptor.storageMode = MTLStorageModePrivate;
			swapchain.depth_texture = [device newTextureWithDescriptor:depth_descriptor];
			if (swapchain.depth_texture == nil) {
				fatal("could not create per-view Metal depth texture");
			}
		}
	}

	app.views.resize(view_count);
	app.projection_views.resize(view_count);
	app.depth_infos.resize(view_count);
	for (uint32_t i = 0; i < view_count; ++i) {
		xr_reset(app.views[i], XR_TYPE_VIEW);
		xr_reset(app.projection_views[i], XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW);
		xr_reset(app.depth_infos[i], XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR);
	}
	app.frame_instances.reserve(app.renderer.max_instances);
	app.renderer.initialize(device, app.color_format);

	fprintf(stderr, "psvr2-openxr-test: %u views, %ux%u per eye, Metal format %lld%s%s%s\n", view_count,
	        app.swapchains[0].width, app.swapchains[0].height, (long long)app.color_format,
	        app.submit_depth_layer ? ", XR_KHR_composition_layer_depth enabled" : "",
	        app.gaze_foveation ? ", gaze-driven Metal VRR enabled" : "",
	        app.standard_foveation ? (app.standard_eye_foveation ? ", FB/META runtime-owned eye foveation enabled"
	                                                             : ", FB fixed Metal foveation enabled")
	                               : "");
}

static XrPosef
head_pose_for_frame(application &app, XrTime predicted_display_time)
{
	XrSpaceLocation location = xr_struct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
	XrResult result = app.xr.locate_space(app.view_space, app.app_space, predicted_display_time, &location);
	if (XR_SUCCEEDED(result) &&
	    (location.locationFlags &
	     (XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) ==
	        (XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
		return location.pose;
	}

	XrPosef fallback = app.views[0].pose;
	fallback.position.x = 0.5f * (app.views[0].pose.position.x + app.views[1].pose.position.x);
	fallback.position.y = 0.5f * (app.views[0].pose.position.y + app.views[1].pose.position.y);
	fallback.position.z = 0.5f * (app.views[0].pose.position.z + app.views[1].pose.position.z);
	return fallback;
}


static bool
read_existing_gaze_calibration(gaze_calibration_state &state)
{
	char path[4096];
	const int length = u_file_get_path_in_config_dir("psvr2/gaze_user_calibration.txt", path, sizeof(path));
	if (length <= 0 || length >= (int)sizeof(path)) {
		return false;
	}
	FILE *file = fopen(path, "r");
	if (file == nullptr) {
		return false;
	}

	char magic[64] = {};
	float yaw_gain = 1.0f;
	float yaw_offset = 0.0f;
	float pitch_gain = 1.0f;
	float pitch_offset = 0.0f;
	int fields = fscanf(file, "%63s %f %f %f %f", magic, &yaw_gain, &yaw_offset, &pitch_gain, &pitch_offset);
	fclose(file);
	if (fields != 5 || strcmp(magic, "PSVR2_GAZE_USER_CALIBRATION_V1") != 0 || !std::isfinite(yaw_gain) ||
	    yaw_gain < 0.5f || yaw_gain > 1.5f || !std::isfinite(pitch_gain) || pitch_gain < 0.5f ||
	    pitch_gain > 1.5f || !std::isfinite(yaw_offset) || !std::isfinite(pitch_offset) ||
	    std::abs(yaw_offset) > 20.0f || std::abs(pitch_offset) > 20.0f) {
		return false;
	}

	state.prior_yaw_gain = yaw_gain;
	state.prior_yaw_offset_deg = yaw_offset;
	state.prior_pitch_gain = pitch_gain;
	state.prior_pitch_offset_deg = pitch_offset;
	state.prior_loaded = true;
	return true;
}

static float
median_sample(std::vector<float> values)
{
	if (values.empty()) {
		return 0.0f;
	}
	std::sort(values.begin(), values.end());
	const size_t mid = values.size() / 2;
	if ((values.size() & 1u) != 0) {
		return values[mid];
	}
	return 0.5f * (values[mid - 1] + values[mid]);
}

static bool
fit_linear_calibration(
    const std::vector<float> &measured, bool yaw_axis, float *out_gain, float *out_offset, float *out_rms)
{
	if (measured.size() != k_gaze_calibration_targets.size()) {
		return false;
	}

	double sx = 0.0;
	double sy = 0.0;
	double sxx = 0.0;
	double sxy = 0.0;
	for (size_t i = 0; i < measured.size(); ++i) {
		const double x = measured[i];
		const double y =
		    yaw_axis ? k_gaze_calibration_targets[i].yaw_deg : k_gaze_calibration_targets[i].pitch_deg;
		sx += x;
		sy += y;
		sxx += x * x;
		sxy += x * y;
	}
	const double n = (double)measured.size();
	const double denominator = n * sxx - sx * sx;
	if (fabs(denominator) < 1e-6) {
		return false;
	}
	const double gain = (n * sxy - sx * sy) / denominator;
	const double offset = (sy - gain * sx) / n;

	double squared_error = 0.0;
	for (size_t i = 0; i < measured.size(); ++i) {
		const double expected =
		    yaw_axis ? k_gaze_calibration_targets[i].yaw_deg : k_gaze_calibration_targets[i].pitch_deg;
		const double error = gain * measured[i] + offset - expected;
		squared_error += error * error;
	}
	*out_gain = (float)gain;
	*out_offset = (float)offset;
	*out_rms = (float)sqrt(squared_error / n);
	return true;
}

static bool
write_gaze_calibration(float yaw_gain, float yaw_offset, float pitch_gain, float pitch_offset)
{
	char directory_path[4096], path[4096];
	const int dir_length = u_file_get_path_in_config_dir("psvr2", directory_path, sizeof(directory_path));
	const int length = u_file_get_path_in_config_dir("psvr2/gaze_user_calibration.txt", path, sizeof(path));
	if (dir_length <= 0 || dir_length >= (int)sizeof(directory_path) || length <= 0 ||
	    length >= (int)sizeof(path)) {
		return false;
	}
	NSString *directory = [[NSFileManager defaultManager] stringWithFileSystemRepresentation:directory_path
	                                                                                  length:dir_length];
	NSError *error = nil;
	if (![[NSFileManager defaultManager] createDirectoryAtPath:directory
	                               withIntermediateDirectories:YES
	                                                attributes:nil
	                                                     error:&error]) {
		fprintf(stderr, "psvr2-openxr-test: could not create gaze calibration directory: %s\n",
		        [[error localizedDescription] UTF8String]);
		return false;
	}
	char contents[128];
	const int size = snprintf(contents, sizeof(contents), "PSVR2_GAZE_USER_CALIBRATION_V1 %.9g %.9g %.9g %.9g\n",
	                          yaw_gain, yaw_offset, pitch_gain, pitch_offset);
	if (size <= 0 || size >= (int)sizeof(contents) || u_file_write_private_atomic(path, contents, size) != 0) {
		fprintf(stderr, "psvr2-openxr-test: could not write gaze calibration.\n");
		return false;
	}
	fprintf(stderr, "psvr2-openxr-test: saved gaze calibration to %s\n", path);
	return true;
}

static bool
locate_gaze_relative_to_view(application &app,
                             XrTime predicted_display_time,
                             float *out_yaw_deg,
                             float *out_pitch_deg,
                             bool already_synced = false)
{
	XrActiveActionSet active_set{app.gaze_action_set, XR_NULL_PATH};
	XrActionsSyncInfo sync_info = xr_struct<XrActionsSyncInfo>(XR_TYPE_ACTIONS_SYNC_INFO);
	sync_info.countActiveActionSets = 1;
	sync_info.activeActionSets = &active_set;
	if (!already_synced && app.xr.sync_actions(app.session, &sync_info) != XR_SUCCESS) {
		return false;
	}

	XrActionStateGetInfo get_info = xr_struct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
	get_info.action = app.gaze_action;
	get_info.subactionPath = app.gaze_subaction_path;
	XrActionStatePose pose_state = xr_struct<XrActionStatePose>(XR_TYPE_ACTION_STATE_POSE);
	if (XR_FAILED(app.xr.get_action_state_pose(app.session, &get_info, &pose_state)) ||
	    pose_state.isActive != XR_TRUE) {
		return false;
	}

	XrSpaceLocation location = xr_struct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
	if (XR_FAILED(app.xr.locate_space(app.gaze_space, app.view_space, predicted_display_time, &location))) {
		return false;
	}
	const XrSpaceLocationFlags required =
	    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
	    (already_synced ? XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT : XR_SPACE_LOCATION_POSITION_VALID_BIT);
	if ((location.locationFlags & required) != required) {
		return false;
	}

	const simd_float3 direction = rotate_vector(location.pose.orientation, make_float3(0.0f, 0.0f, -1.0f));
	*out_yaw_deg = atan2f(direction.x, -direction.z) * 180.0f / (float)M_PI;
	*out_pitch_deg =
	    atan2f(direction.y, sqrtf(direction.x * direction.x + direction.z * direction.z)) * 180.0f / (float)M_PI;
	return true;
}

static bool
solve_gaze_calibration(const gaze_calibration_state &state, gaze_correction &fit)
{
	float yaw_gain, yaw_offset, pitch_gain, pitch_offset;
	if (!fit_linear_calibration(state.measured_yaw, true, &yaw_gain, &yaw_offset, &fit.yaw_rms) ||
	    !fit_linear_calibration(state.measured_pitch, false, &pitch_gain, &pitch_offset, &fit.pitch_rms)) {
		return false;
	}
	// Compose the residual with the active correction. Saved driver yaw is
	// left-positive; OpenXR view yaw in the fit above is right-positive.
	fit.yaw_gain = yaw_gain * state.prior_yaw_gain;
	fit.yaw_offset = yaw_gain * state.prior_yaw_offset_deg - yaw_offset;
	fit.pitch_gain = pitch_gain * state.prior_pitch_gain;
	fit.pitch_offset = pitch_gain * state.prior_pitch_offset_deg + pitch_offset;
	return isfinite(fit.yaw_gain) && fit.yaw_gain >= 0.5f && fit.yaw_gain <= 1.5f && isfinite(fit.pitch_gain) &&
	       fit.pitch_gain >= 0.5f && fit.pitch_gain <= 1.5f && isfinite(fit.yaw_offset) &&
	       fabsf(fit.yaw_offset) <= 20.0f && isfinite(fit.pitch_offset) && fabsf(fit.pitch_offset) <= 20.0f;
}

static void
finish_gaze_calibration(application &app)
{
	gaze_correction fit;
	if (!solve_gaze_calibration(app.gaze_calibration, fit)) {
		fatal("gaze calibration could not produce a correction within bounds");
	}
	if (!write_gaze_calibration(fit.yaw_gain, fit.yaw_offset, fit.pitch_gain, fit.pitch_offset)) {
		fatal("failed to save gaze calibration");
	}
	fprintf(stderr, "psvr2-openxr-test: gaze calibration saved (yaw RMS %.2f, pitch RMS %.2f degrees)\n",
	        fit.yaw_rms, fit.pitch_rms);
	app.gaze_calibration.finished = true;
	app.exit_requested = true;
}

static void
update_gaze_calibration(application &app, XrTime predicted_display_time, const XrPosef &head_pose)
{
	gaze_calibration_state &state = app.gaze_calibration;
	if (state.finished || state.target_index >= k_gaze_calibration_targets.size()) {
		return;
	}

	const gaze_calibration_target target = k_gaze_calibration_targets[state.target_index];
	if (state.target_started == 0) {
		state.target_started = predicted_display_time;
		state.current_yaw_samples.clear();
		state.current_pitch_samples.clear();
		fprintf(stderr, "psvr2-openxr-test: calibration target %zu/%zu: yaw %+0.1f deg, pitch %+0.1f deg\n",
		        state.target_index + 1, k_gaze_calibration_targets.size(), target.yaw_deg, target.pitch_deg);
	}

	const XrDuration elapsed = predicted_display_time - state.target_started;
	const XrDuration settle_ns = 900000000;
	const XrDuration capture_ns = 1200000000;
	const bool collecting = elapsed >= settle_ns && elapsed < settle_ns + capture_ns;

	if (collecting) {
		float yaw_deg = 0.0f;
		float pitch_deg = 0.0f;
		if (locate_gaze_relative_to_view(app, predicted_display_time, &yaw_deg, &pitch_deg)) {
			state.current_yaw_samples.push_back(yaw_deg);
			state.current_pitch_samples.push_back(pitch_deg);
		}
	}

	const float yaw = target.yaw_deg * (float)M_PI / 180.0f;
	const float pitch = target.pitch_deg * (float)M_PI / 180.0f;
	const simd_float3 local_direction = make_float3(sinf(yaw) * cosf(pitch), sinf(pitch), -cosf(yaw) * cosf(pitch));
	const simd_float3 world_direction = rotate_vector(head_pose.orientation, local_direction);
	const simd_float3 position = xr_position(head_pose.position) + world_direction * 2.0f;
	const simd_float3 right = rotate_vector(head_pose.orientation, make_float3(1.0f, 0.0f, 0.0f));
	const simd_float3 up = rotate_vector(head_pose.orientation, make_float3(0.0f, 1.0f, 0.0f));
	const simd_float4 color =
	    collecting ? make_float4(0.20f, 1.0f, 0.30f, 1.0f) : make_float4(0.15f, 0.75f, 1.0f, 1.0f);
	app.frame_instances.push_back(
	    {basis_model(position, right, up, -world_direction, make_float3(0.022f, 0.022f, 0.022f)), color});

	if (elapsed >= settle_ns + capture_ns) {
		if (state.current_yaw_samples.size() < 30 || state.current_pitch_samples.size() < 30) {
			fprintf(stderr, "psvr2-openxr-test: insufficient valid gaze samples (%zu); repeating target\n",
			        state.current_yaw_samples.size());
			state.target_started = 0;
			return;
		}

		const float measured_yaw = median_sample(state.current_yaw_samples);
		const float measured_pitch = median_sample(state.current_pitch_samples);
		state.measured_yaw.push_back(measured_yaw);
		state.measured_pitch.push_back(measured_pitch);
		fprintf(stderr,
		        "psvr2-openxr-test: captured target %zu: measured yaw %+0.2f, pitch %+0.2f deg "
		        "(%zu samples)\n",
		        state.target_index + 1, measured_yaw, measured_pitch, state.current_yaw_samples.size());

		state.target_index++;
		state.target_started = 0;
		if (state.target_index == k_gaze_calibration_targets.size()) {
			finish_gaze_calibration(app);
		}
	}
}


static float
clampf01(float value)
{
	return fmaxf(0.0f, fminf(1.0f, value));
}

static void
release_gaze_foveation_resources(view_swapchain &swapchain)
{
	[swapchain.foveation_rate_map release];
	swapchain.foveation_rate_map = nil;
	[swapchain.foveation_rate_data release];
	swapchain.foveation_rate_data = nil;
	[swapchain.foveation_color_texture release];
	swapchain.foveation_color_texture = nil;
	[swapchain.foveation_depth_texture release];
	swapchain.foveation_depth_texture = nil;
	swapchain.foveation_zone_x = -1;
	swapchain.foveation_zone_y = -1;
	swapchain.foveation_physical_width = 0;
	swapchain.foveation_physical_height = 0;
	swapchain.foveation_profile_revision = 0;
}

static XrFoveationLevelFB
xr_fb_foveation_level_from_index(int index)
{
	switch (index) {
	case U_FOVEATION_PROFILE_REFERENCE: return XR_FOVEATION_LEVEL_LOW_FB;
	case U_FOVEATION_PROFILE_STRONG: return XR_FOVEATION_LEVEL_MEDIUM_FB;
	case U_FOVEATION_PROFILE_AGGRESSIVE:
	case U_FOVEATION_PROFILE_AGGRESSIVE_PLUS:
	case U_FOVEATION_PROFILE_NEAR_EXTREME:
	case U_FOVEATION_PROFILE_EXTREME: return XR_FOVEATION_LEVEL_HIGH_FB;
	default: return XR_FOVEATION_LEVEL_LOW_FB;
	}
}

static void
update_standard_foveation(application &app, bool verbose)
{
	if (!app.standard_foveation || app.standard_foveation_profile == XR_NULL_HANDLE) {
		return;
	}

	for (uint32_t i = 0; i < app.swapchains.size(); ++i) {
		view_swapchain &swapchain = app.swapchains[i];

		XrSwapchainStateFoveationFB update =
		    xr_struct<XrSwapchainStateFoveationFB>(XR_TYPE_SWAPCHAIN_STATE_FOVEATION_FB);
		update.flags = 0;
		update.profile = app.standard_foveation_profile;
		check_xr(app.xr.update_swapchain_fb(swapchain.handle,
		                                    reinterpret_cast<const XrSwapchainStateBaseHeaderFB *>(&update)),
		         "xrUpdateSwapchainFB(foveation)");

		XrFoveationMetalStateMNDX native =
		    xr_struct<XrFoveationMetalStateMNDX>(XR_TYPE_FOVEATION_METAL_STATE_MNDX);
		check_xr(app.xr.get_foveation_metal_state_mndx(swapchain.handle, i, 0, &native),
		         "xrGetFoveationMetalStateMNDX");

		swapchain.standard_foveation_rate_map =
		    (__bridge id<MTLRasterizationRateMap>)native.rasterizationRateMap;
		swapchain.standard_foveation_revision = native.revision;
		swapchain.standard_foveation_physical_width = native.physicalWidth;
		swapchain.standard_foveation_physical_height = native.physicalHeight;

		if (native.foveationEnabled != XR_TRUE || swapchain.standard_foveation_rate_map == nil) {
			fatal("standard FB foveation update returned no Metal rate map");
		}

		if (verbose) {
			fprintf(stderr,
			        "psvr2-openxr-test: FB Metal eye=%u revision=%u logical=%ux%u physical=%ux%u map=%p\n",
			        i, native.revision, swapchain.width, swapchain.height, native.physicalWidth,
			        native.physicalHeight, native.rasterizationRateMap);
		}
	}

	app.standard_foveation_frame_count++;
	if (app.standard_eye_foveation && app.xr.get_foveation_eye_tracked_state_meta != nullptr &&
	    (verbose || (app.standard_foveation_frame_count % 120) == 1)) {
		XrFoveationEyeTrackedStateMETA state =
		    xr_struct<XrFoveationEyeTrackedStateMETA>(XR_TYPE_FOVEATION_EYE_TRACKED_STATE_META);
		check_xr(app.xr.get_foveation_eye_tracked_state_meta(app.session, &state),
		         "xrGetFoveationEyeTrackedStateMETA");
		fprintf(stderr,
		        "psvr2-openxr-test: META eye foveation valid=%d left=(%+.3f,%+.3f) right=(%+.3f,%+.3f)\n",
		        (state.flags & XR_FOVEATION_EYE_TRACKED_STATE_VALID_BIT_META) != 0, state.foveationCenter[0].x,
		        state.foveationCenter[0].y, state.foveationCenter[1].x, state.foveationCenter[1].y);
	}
}

static void
create_standard_foveation_resources(application &app)
{
	if (!app.standard_foveation) {
		return;
	}

	XrFoveationEyeTrackedProfileCreateInfoMETA eye_info = xr_struct<XrFoveationEyeTrackedProfileCreateInfoMETA>(
	    XR_TYPE_FOVEATION_EYE_TRACKED_PROFILE_CREATE_INFO_META);
	eye_info.flags = 0;

	XrFoveationLevelProfileCreateInfoFB level_info =
	    xr_struct<XrFoveationLevelProfileCreateInfoFB>(XR_TYPE_FOVEATION_LEVEL_PROFILE_CREATE_INFO_FB);
	level_info.level = xr_fb_foveation_level_from_index(app.foveation_profile_index);
	level_info.verticalOffset = 0.0f;
	level_info.dynamic = XR_FOVEATION_DYNAMIC_DISABLED_FB;
	if (app.standard_eye_foveation) {
		level_info.next = &eye_info;
	}

	XrFoveationProfileCreateInfoFB create_info =
	    xr_struct<XrFoveationProfileCreateInfoFB>(XR_TYPE_FOVEATION_PROFILE_CREATE_INFO_FB);
	create_info.next = &level_info;
	check_xr(app.xr.create_foveation_profile_fb(app.session, &create_info, &app.standard_foveation_profile),
	         "xrCreateFoveationProfileFB");

	const struct u_foveation_profile *named = u_foveation_profile_get(app.foveation_profile_index);
	fprintf(stderr,
	        "psvr2-openxr-test: standard FB foveation profile=%s level=%d%s; "
	        "XR_EXT_eye_gaze_interaction %s\n",
	        named != nullptr ? named->name : "unknown", (int)level_info.level,
	        app.standard_eye_foveation ? " + META eye-tracked" : "",
	        app.test_gaze ? "enabled separately" : "NOT enabled");

	/*
	 * Fixed state only needs to be applied once. Eye-tracked state is updated
	 * every rendered frame below so the runtime can refresh its private gaze
	 * centre and native Metal map.
	 */
	update_standard_foveation(app, true);

	if (app.fb_sparse_check) {
		// A different level guarantees a different Metal map on sparse frames.
		level_info.level = level_info.level == XR_FOVEATION_LEVEL_HIGH_FB ? XR_FOVEATION_LEVEL_LOW_FB
		                                                                  : XR_FOVEATION_LEVEL_HIGH_FB;
		check_xr(app.xr.create_foveation_profile_fb(app.session, &create_info, &app.fb_sparse_alt_profile),
		         "xrCreateFoveationProfileFB(sparse alternate)");
		fprintf(stderr,
		        "psvr2-openxr-test: FB sparse-frame check: odd frames switch to level=%d and re-submit the "
		        "previous images unrendered; the runtime must keep sampling them with their render map "
		        "(OXR_DEBUG_FOVEATION_BINDING=1 logs what xrEndFrame submits)\n",
		        (int)level_info.level);
	}
}

/*
 * Sparse frame: move the runtime to a different foveation state and even
 * query its map, exactly like an application that is about to render, but then
 * submit the previously released images without rendering. The compositor must
 * still sample each image with the map it was rendered with.
 */
static void
apply_fb_sparse_alternate(application &app)
{
	const bool verbose = app.fb_sparse_frame < 12 || (app.fb_sparse_frame % 240) < 2;
	for (uint32_t i = 0; i < app.swapchains.size(); ++i) {
		view_swapchain &swapchain = app.swapchains[i];
		XrSwapchainStateFoveationFB update =
		    xr_struct<XrSwapchainStateFoveationFB>(XR_TYPE_SWAPCHAIN_STATE_FOVEATION_FB);
		update.profile = app.fb_sparse_alt_profile;
		check_xr(app.xr.update_swapchain_fb(swapchain.handle,
		                                    reinterpret_cast<const XrSwapchainStateBaseHeaderFB *>(&update)),
		         "xrUpdateSwapchainFB(sparse alternate)");
		XrFoveationMetalStateMNDX native =
		    xr_struct<XrFoveationMetalStateMNDX>(XR_TYPE_FOVEATION_METAL_STATE_MNDX);
		check_xr(app.xr.get_foveation_metal_state_mndx(swapchain.handle, i, 0, &native),
		         "xrGetFoveationMetalStateMNDX(sparse alternate)");
		if (verbose) {
			fprintf(stderr,
			        "psvr2-openxr-test: sparse frame %llu eye=%u: runtime now revision=%u physical=%ux%u; "
			        "re-submitting image rendered with revision=%u physical=%ux%u\n",
			        (unsigned long long)app.fb_sparse_frame, i, native.revision, native.physicalWidth,
			        native.physicalHeight, swapchain.standard_foveation_revision,
			        swapchain.standard_foveation_physical_width,
			        swapchain.standard_foveation_physical_height);
		}
	}
}

static bool
update_gaze_foveation_map(
    application &app, size_t eye, XrTime predicted_display_time, float gaze_yaw_deg, float gaze_pitch_deg)
{
	if (!app.gaze_foveation || eye >= app.swapchains.size()) {
		return false;
	}

	view_swapchain &swapchain = app.swapchains[eye];
	const XrFovf &fov = app.views[eye].fov;
	const float yaw_rad = gaze_yaw_deg * (float)M_PI / 180.0f;
	const float pitch_rad = gaze_pitch_deg * (float)M_PI / 180.0f;
	const float tangent_x = tanf(yaw_rad);
	const float tangent_y = tanf(pitch_rad);
	const float left = tanf(fov.angleLeft);
	const float right = tanf(fov.angleRight);
	const float down = tanf(fov.angleDown);
	const float up = tanf(fov.angleUp);

	float u = (tangent_x - left) / (right - left);
	float v = 1.0f - (tangent_y - down) / (up - down);
	u = clampf01(u);
	v = clampf01(v);

	static const int zone_count = M_METAL_FOVEATION_ZONE_COUNT;
	static_assert(zone_count == M_METAL_FOVEATION_ZONE_COUNT);
	int zone_x = (int)fminf((float)(zone_count - 1), floorf(u * zone_count));
	int zone_y = (int)fminf((float)(zone_count - 1), floorf(v * zone_count));

	/*
	 * Keep the current cell until gaze moves a little beyond its boundary.
	 * This avoids rebuilding immutable Metal rate maps when filtered gaze
	 * jitters on a 16x16 cell edge.
	 */
	if (swapchain.foveation_rate_map != nil) {
		const float cell = 1.0f / (float)zone_count;
		const float margin = 0.18f * cell;
		const float x_min = swapchain.foveation_zone_x * cell - margin;
		const float x_max = (swapchain.foveation_zone_x + 1) * cell + margin;
		const float y_min = swapchain.foveation_zone_y * cell - margin;
		const float y_max = (swapchain.foveation_zone_y + 1) * cell + margin;
		if (u >= x_min && u < x_max) {
			zone_x = swapchain.foveation_zone_x;
		}
		if (v >= y_min && v < y_max) {
			zone_y = swapchain.foveation_zone_y;
		}
	}
	if (swapchain.foveation_rate_map != nil && zone_x == swapchain.foveation_zone_x &&
	    zone_y == swapchain.foveation_zone_y &&
	    swapchain.foveation_profile_revision == app.foveation_profile_revision) {
		return true;
	}

	id<MTLDevice> device = [app.command_queue device];
	if (![device supportsRasterizationRateMapWithLayerCount:1]) {
		fatal("Metal device does not support variable rasterization rate maps");
	}

	const struct u_foveation_profile *active_profile = u_foveation_profile_get(app.foveation_profile_index);
	struct m_metal_foveation_map built_map = {};
	if (!m_metal_foveation_map_build((void *)device, swapchain.width, swapchain.height, zone_x, zone_y,
	                                 active_profile, &built_map)) {
		fatal("could not create Metal gaze foveation rasterization rate map");
	}

	id<MTLRasterizationRateMap> rate_map = (id<MTLRasterizationRateMap>)built_map.rate_map;
	const MTLSize physical_size = MTLSizeMake(built_map.physical_width, built_map.physical_height, 1);

	id<MTLTexture> color_texture = swapchain.foveation_color_texture;
	id<MTLTexture> depth_texture = swapchain.foveation_depth_texture;
	const bool size_changed = swapchain.foveation_physical_width != physical_size.width ||
	                          swapchain.foveation_physical_height != physical_size.height;
	if (size_changed || color_texture == nil || depth_texture == nil) {
		MTLTextureDescriptor *color_desc =
		    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:app.color_format
		                                                       width:physical_size.width
		                                                      height:physical_size.height
		                                                   mipmapped:NO];
		color_desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		color_desc.storageMode = MTLStorageModePrivate;
		color_texture = [device newTextureWithDescriptor:color_desc];

		MTLTextureDescriptor *depth_desc =
		    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
		                                                       width:physical_size.width
		                                                      height:physical_size.height
		                                                   mipmapped:NO];
		depth_desc.usage = MTLTextureUsageRenderTarget;
		depth_desc.storageMode = MTLStorageModePrivate;
		depth_texture = [device newTextureWithDescriptor:depth_desc];
		if (color_texture == nil || depth_texture == nil) {
			[color_texture release];
			[depth_texture release];
			[rate_map release];
			fatal("could not allocate Metal gaze foveation intermediate textures");
		}

		[swapchain.foveation_color_texture release];
		[swapchain.foveation_depth_texture release];
		swapchain.foveation_color_texture = color_texture;
		swapchain.foveation_depth_texture = depth_texture;
		swapchain.foveation_physical_width = (uint32_t)physical_size.width;
		swapchain.foveation_physical_height = (uint32_t)physical_size.height;
	}

	const MTLSizeAndAlign parameter_size = [rate_map parameterBufferSizeAndAlign];
	id<MTLBuffer> rate_data = [device newBufferWithLength:parameter_size.size options:MTLResourceStorageModeShared];
	if (rate_data == nil) {
		[rate_map release];
		fatal("could not allocate Metal gaze foveation rate-map parameter buffer");
	}
	[rate_map copyParameterDataToBuffer:rate_data offset:0];

	[swapchain.foveation_rate_map release];
	[swapchain.foveation_rate_data release];
	swapchain.foveation_rate_map = rate_map;
	swapchain.foveation_rate_data = rate_data;
	swapchain.foveation_zone_x = zone_x;
	swapchain.foveation_zone_y = zone_y;
	swapchain.foveation_profile_revision = app.foveation_profile_revision;

	const double logical_pixels = (double)swapchain.width * (double)swapchain.height;
	const double physical_pixels = (double)physical_size.width * (double)physical_size.height;
	fprintf(stderr,
	        "psvr2-openxr-test: eye %zu foveation gaze=(%+.1f,%+.1f)deg zone=(%d,%d) "
	        "physical=%zux%zu %.1f%% of full pixels profile=%s\n",
	        eye, gaze_yaw_deg, gaze_pitch_deg, zone_x, zone_y, physical_size.width, physical_size.height,
	        100.0 * physical_pixels / logical_pixels, u_foveation_profile_get(app.foveation_profile_index)->name);
	return true;
}

static void
encode_gaze_foveation_resolve(application &app,
                              view_swapchain &swapchain,
                              id<MTLCommandBuffer> command_buffer,
                              id<MTLTexture> destination)
{
	if (swapchain.foveation_rate_map == nil || swapchain.foveation_rate_data == nil ||
	    swapchain.foveation_color_texture == nil) {
		fatal("gaze foveation resolve requested without initialized resources");
	}

	MTLRenderPassDescriptor *resolve_pass = [MTLRenderPassDescriptor renderPassDescriptor];
	resolve_pass.colorAttachments[0].texture = destination;
	resolve_pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
	resolve_pass.colorAttachments[0].storeAction = MTLStoreActionStore;

	id<MTLRenderCommandEncoder> resolve_encoder = [command_buffer renderCommandEncoderWithDescriptor:resolve_pass];
	if (resolve_encoder == nil) {
		fatal("could not create gaze foveation resolve encoder");
	}
	[resolve_encoder setRenderPipelineState:app.renderer.foveation_resolve_pipeline];
	[resolve_encoder setFragmentBuffer:swapchain.foveation_rate_data offset:0 atIndex:0];
	[resolve_encoder setFragmentTexture:swapchain.foveation_color_texture atIndex:0];
	[resolve_encoder
	    setViewport:MTLViewport{0.0, 0.0, (double)swapchain.width, (double)swapchain.height, 0.0, 1.0}];
	[resolve_encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[resolve_encoder endEncoding];
}

static void
append_gaze_marker(application &app, XrTime predicted_display_time)
{
	if (!app.test_gaze || app.gaze_space == XR_NULL_HANDLE) {
		return;
	}

	if (XR_FAILED(sync_diagnostic_actions(app))) {
		return;
	}

	XrActionStateGetInfo get_info = xr_struct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
	get_info.action = app.gaze_action;
	get_info.subactionPath = app.gaze_subaction_path;
	XrActionStatePose pose_state = xr_struct<XrActionStatePose>(XR_TYPE_ACTION_STATE_POSE);
	if (XR_FAILED(app.xr.get_action_state_pose(app.session, &get_info, &pose_state)) ||
	    pose_state.isActive != XR_TRUE) {
		app.gaze_frame_count++;
		if ((app.gaze_frame_count % 120) == 0) {
			fprintf(stderr, "psvr2-openxr-test: gaze action inactive\n");
		}
		return;
	}

	XrSpaceLocation location = xr_struct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
	XrResult locate_result = app.xr.locate_space(app.gaze_space, app.app_space, predicted_display_time, &location);
	app.gaze_frame_count++;
	const XrSpaceLocationFlags required =
	    XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
	if (XR_FAILED(locate_result) || (location.locationFlags & required) != required) {
		if ((app.gaze_frame_count % 120) == 0) {
			fprintf(stderr, "psvr2-openxr-test: gaze active but pose invalid (flags=0x%llx)\n",
			        (unsigned long long)location.locationFlags);
		}
		return;
	}

	app.gaze_valid_count++;
	const simd_float3 origin = xr_position(location.pose.position);
	const simd_float3 direction = rotate_vector(location.pose.orientation, make_float3(0.0f, 0.0f, -1.0f));
	const simd_float3 target = origin + direction * 2.0f;
	const simd_float3 right = rotate_vector(location.pose.orientation, make_float3(1.0f, 0.0f, 0.0f));
	const simd_float3 up = rotate_vector(location.pose.orientation, make_float3(0.0f, 1.0f, 0.0f));
	const simd_float3 back = -direction;
	const simd_float4 color = make_float4(1.0f, 0.95f, 0.05f, 1.0f);

	app.frame_instances.push_back(
	    {basis_model(target, right, up, back, make_float3(0.025f, 0.025f, 0.025f)), color});

	if ((app.gaze_valid_count % 120) == 1) {
		fprintf(stderr, "psvr2-openxr-test: gaze valid dir=(%+.3f,%+.3f,%+.3f) target2m=(%+.2f,%+.2f,%+.2f)\n",
		        direction.x, direction.y, direction.z, target.x, target.y, target.z);
	}
}


static void
append_controller_markers(application &app, XrTime predicted_display_time)
{
	if (!app.test_generic_controller)
		return;
	const XrSpaceLocationFlags valid =
	    XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
	const XrSpaceLocationFlags tracked =
	    XR_SPACE_LOCATION_POSITION_TRACKED_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
	for (size_t hand = 0; hand < 2; ++hand) {
		for (size_t kind = 0; kind < 2; ++kind) {
			const XrAction action = kind == 0 ? app.controller_grip_action : app.controller_aim_action;
			const XrSpace space =
			    kind == 0 ? app.controller_grip_spaces[hand] : app.controller_aim_spaces[hand];
			XrActionStateGetInfo info = xr_struct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
			info.action = action;
			info.subactionPath = app.controller_hand_paths[hand];
			XrActionStatePose state = xr_struct<XrActionStatePose>(XR_TYPE_ACTION_STATE_POSE);
			XrSpaceLocation location = xr_struct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
			XrSpaceVelocity velocity = xr_struct<XrSpaceVelocity>(XR_TYPE_SPACE_VELOCITY);
			location.next = &velocity;
			XrResult result = app.xr.get_action_state_pose(app.session, &info, &state);
			const bool active = XR_SUCCEEDED(result) && state.isActive == XR_TRUE;
			if (space != XR_NULL_HANDLE && active) {
				result = app.xr.locate_space(space, app.app_space, predicted_display_time, &location);
			}
			if (XR_FAILED(result) || !active) {
				location.locationFlags = 0;
				velocity.velocityFlags = 0;
			}
			location.next = nullptr;
			app.controller_samples[hand][kind] = {location, velocity, result, active};
			const bool have_pose = (location.locationFlags & valid) == valid;
			const bool is_tracked = (location.locationFlags & tracked) == tracked;
			if (location.locationFlags != app.controller_pose_flags[hand][kind] ||
			    (app.controller_frame_count % 120) == 1) {
				fprintf(stderr,
				        "psvr2-openxr-test: %s %s flags=0x%llx valid=%d tracked=%d "
				        "position=(%+.3f,%+.3f,%+.3f)\n",
				        hand == 0 ? "left" : "right", kind == 0 ? "grip" : "aim",
				        (unsigned long long)location.locationFlags, have_pose, is_tracked,
				        have_pose ? location.pose.position.x : 0.0f,
				        have_pose ? location.pose.position.y : 0.0f,
				        have_pose ? location.pose.position.z : 0.0f);
				app.controller_pose_flags[hand][kind] = location.locationFlags;
			}
			if (!have_pose)
				continue;
			const simd_float4 color = !is_tracked ? make_float4(0.45f, 0.45f, 0.45f, 1.0f)
			                          : hand == 0 ? make_float4(0.05f, 0.85f, 1.0f, 1.0f)
			                                      : make_float4(1.0f, 0.35f, 0.05f, 1.0f);
			const simd_float3 right = rotate_vector(location.pose.orientation, make_float3(1, 0, 0));
			const simd_float3 up = rotate_vector(location.pose.orientation, make_float3(0, 1, 0));
			const simd_float3 back = rotate_vector(location.pose.orientation, make_float3(0, 0, 1));
			const simd_float3 origin = xr_position(location.pose.position);
			if (kind == 0) {
				app.frame_instances.push_back(
				    {basis_model(origin, right, up, back, make_float3(0.06f, 0.06f, 0.06f)), color});
			} else {
				// OpenXR aim points along local -Z. Centre the ray halfway along its 0.4 m length.
				app.frame_instances.push_back({basis_model(origin - back * 0.20f, right, up, back,
				                                           make_float3(0.006f, 0.006f, 0.40f)),
				                               color});
			}
		}
	}
}

// These head-relative panels require no controller pose, so input can be checked after optical loss.
static void
append_controller_input_panels(application &app, const XrPosef &head_pose)
{
	if (!app.test_generic_controller)
		return;
	diagnostic_scene panel;
	panel.origin = xr_position(head_pose.position);
	panel.right = rotate_vector(head_pose.orientation, make_float3(1, 0, 0));
	panel.up = rotate_vector(head_pose.orientation, make_float3(0, 1, 0));
	panel.forward = rotate_vector(head_pose.orientation, make_float3(0, 0, -1));
	const float s = app.controller_panel_scale;
	if (s <= 0.0f)
		return;
	const simd_float4 off = make_float4(0.35f, 0.38f, 0.42f, 1);
	const simd_float4 on = make_float4(0.15f, 1, 0.25f, 1);
	const simd_float4 inactive = make_float4(1, 0.12f, 0.12f, 1);
	for (size_t hand = 0; hand < 2; ++hand) {
		const float x = hand == 0 ? -0.18f : 0.18f;
		/*
		 * Layout at full size, then scaled about the panel centre (x, -0.20). Smaller panels also move out
		 * and down, towards the lower corners of the view, to leave the centre clear.
		 */
		const float cx = x * (1.0f + 0.45f * (1.0f - s)), cy = -0.20f - 0.08f * (1.0f - s);
		auto box = [&](float bx, float by, float z, simd_float3 size, simd_float4 color) {
			add_world_box(panel, cx + (bx - x) * s, cy + (by + 0.20f) * s, z,
			              make_float3(size.x * s, size.y * s, size.z), color);
		};
		auto text = [&](float tx, float ty, float z, float pixel, const char *str, simd_float4 color) {
			add_world_text(panel, cx + (tx - x) * s, cy + (ty + 0.20f) * s, z, pixel * s, str, color);
		};
		const auto &input = app.controller_inputs[hand];
		box(x, -0.20f, 0.82f, make_float3(0.34f, 0.35f, 0.008f), make_float4(0.015f, 0.02f, 0.025f, 1));
		text(x, -0.065f, 0.80f, 0.006f, hand == 0 ? "LEFT" : "RIGHT",
		     hand == 0 ? make_float4(0.05f, 0.85f, 1, 1) : make_float4(1, 0.35f, 0.05f, 1));
		const char *labels[] = {"FACE 1", "FACE 2", "TRIGGER", "GRIP", "STICK"};
		const float levels[] = {input.primary ? 1.0f : 0.0f, input.secondary ? 1.0f : 0.0f,
		                        std::clamp(input.trigger, 0.0f, 1.0f), std::clamp(input.squeeze, 0.0f, 1.0f),
		                        std::min(1.0f, std::hypot(input.stick.x, input.stick.y))};
		for (size_t row = 0; row < 5; ++row) {
			const float y = -0.11f - (float)row * 0.042f;
			const simd_float4 color = !input.active[row] ? inactive : levels[row] > 0.05f ? on : off;
			text(x - 0.04f, y, 0.80f, 0.0045f, labels[row], color);
			box(x + 0.108f, y, 0.80f, make_float3(0.066f, 0.019f, 0.005f), off);
			if (input.active[row] && levels[row] > 0) {
				const float width = 0.066f * levels[row];
				box(x + 0.075f + width / 2, y, 0.795f, make_float3(width, 0.019f, 0.005f), on);
			}
		}
		const auto flags = app.controller_pose_flags[hand][0];
		const XrSpaceLocationFlags valid =
		    XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
		const XrSpaceLocationFlags tracked =
		    XR_SPACE_LOCATION_POSITION_TRACKED_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
		const bool have_pose = (flags & valid) == valid;
		const bool tracking = have_pose && (flags & tracked) == tracked;
		text(x, -0.33f, 0.80f, 0.0045f,
		     tracking    ? "TRACKED"
		     : have_pose ? "POSE ONLY"
		                 : "NO POSE",
		     tracking    ? on
		     : have_pose ? off
		                 : inactive);
	}
	app.frame_instances.insert(app.frame_instances.end(), panel.world_instances.begin(),
	                           panel.world_instances.end());
}

static void
append_controller_survey(application &app, XrTime time, const XrPosef &head_pose)
{
	auto &capture = app.controller_survey;
	auto &state = capture.state;
	struct timespec clock
	{
	};
	if (clock_gettime(CLOCK_UPTIME_RAW, &clock) != 0)
		fatal("survey host clock unavailable");
	const int64_t now = clock.tv_sec * int64_t{1000000000} + clock.tv_nsec;
	XrSpaceLocation head = xr_struct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
	XrResult head_result = app.xr.locate_space(app.view_space, app.app_space, time, &head);
	if (XR_FAILED(head_result))
		head.locationFlags = 0;
	const XrSpaceLocationFlags head_required =
	    XR_SPACE_LOCATION_POSITION_TRACKED_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT |
	    XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
	const bool usable =
	    app.session_state == XR_SESSION_STATE_FOCUSED && (head.locationFlags & head_required) == head_required;
	bool trigger = false, pause = false, skip = false;
	for (const auto &input : app.controller_inputs) {
		trigger |= input.active[2] && input.trigger > .75f;
		pause |= input.active[0] && input.primary;
		skip |= input.active[1] && input.secondary;
	}
	if (!app.survey_anchor.initialized && state.phase == controller_survey_phase::ready && usable) {
		auto &anchor = app.survey_anchor;
		anchor.origin = xr_position(head.pose.position);
		anchor.up = make_float3(0, 1, 0);
		anchor.forward = rotate_vector(head.pose.orientation, make_float3(0, 0, -1));
		anchor.forward.y = 0;
		if (simd_length(anchor.forward) < .1f)
			anchor.forward = make_float3(0, 0, -1);
		anchor.forward = simd_normalize(anchor.forward);
		anchor.right = simd_cross(anchor.forward, anchor.up);
		anchor.initialized = true;
	}
	const auto &reference = app.survey_anchor;
	const simd_float3 look_target = reference.origin + reference.forward * 2.0f;
	const simd_float3 look_delta = look_target - xr_position(head_pose.position);
	const simd_float3 head_forward = rotate_vector(head_pose.orientation, make_float3(0, 0, -1));
	const float look_error_deg =
	    reference.initialized && simd_length(look_delta) > .01f
	        ? acosf(std::clamp(simd_dot(simd_normalize(look_delta), head_forward), -1.f, 1.f)) * 180.f / (float)M_PI
	        : 180.f;
	const bool facing_forward = reference.initialized && look_error_deg <= 15.f;
	const auto before = state;
	const bool finished = state.phase == controller_survey_phase::complete;
	if (finished && trigger && !state.trigger_down && usable)
		app.exit_requested = true;
	const char *event = state.update(now, usable, trigger, pause, skip, facing_forward);
	if (event) {
		// Skip refers to the trial left, rather than incorrectly labelling its successor.
		capture.event(now, time, event, strcmp(event, "skipped") == 0 ? &before : nullptr);
		fprintf(stderr, "CONTROLLER_SURVEY host_uptime_ns=%lld trial=%zu phase=%s event=%s\n", (long long)now,
		        state.trial, controller_survey_phase_name(state.phase), event);
	}
	const bool complete = state.phase == controller_survey_phase::complete;
	const size_t hand = complete ? 1 : state.hand();
	const auto &pose = controller_survey_plan[state.pose_index()];
	const bool returning = state.phase == controller_survey_phase::recover;
	const float x = (hand == 0 ? -1.f : 1.f) * (returning ? .20f : pose.outward);
	const float y = returning ? -.25f : pose.up;
	const float z = returning ? .45f : pose.forward;
	const auto &anchor = app.survey_anchor;
	const simd_float3 target = anchor.origin + x * anchor.right + y * anchor.up + z * anchor.forward;

	// Log both hands/poses even during invalid tracking, pauses and return-to-view.
	if (capture.samples && !complete) {
		for (size_t h = 0; h < 2; ++h) {
			for (size_t kind = 0; kind < 2; ++kind) {
				const auto &sample = app.controller_samples[h][kind];
				const auto flags = sample.location.locationFlags;
				const auto vf = sample.velocity.velocityFlags;
				const auto &p = sample.location.pose;
				const auto &v = sample.velocity;
				const float nan = NAN;
				fprintf(capture.samples, "%lld,%lld,%zu,%s,%d,%d,%zu,%zu,%d,%d,%llu,%llu",
				        (long long)now, (long long)time, state.trial,
				        controller_survey_phase_name(state.phase), state.paused, usable, h, kind,
				        sample.active, (int)sample.result, (unsigned long long)flags,
				        (unsigned long long)vf);
				const bool pv = (flags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
				const bool qv = (flags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0;
				const bool lv = (vf & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) != 0;
				const bool av = (vf & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT) != 0;
				const float values[] = {pv ? p.position.x : nan,        pv ? p.position.y : nan,
				                        pv ? p.position.z : nan,        qv ? p.orientation.x : nan,
				                        qv ? p.orientation.y : nan,     qv ? p.orientation.z : nan,
				                        qv ? p.orientation.w : nan,     lv ? v.linearVelocity.x : nan,
				                        lv ? v.linearVelocity.y : nan,  lv ? v.linearVelocity.z : nan,
				                        av ? v.angularVelocity.x : nan, av ? v.angularVelocity.y : nan,
				                        av ? v.angularVelocity.z : nan};
				for (float value : values)
					fprintf(capture.samples, ",%.7g", value);
				fprintf(capture.samples, ",%llu", (unsigned long long)head.locationFlags);
				const bool hp = (head.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
				const bool hq = (head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0;
				const float tail[] = {
				    hp ? head.pose.position.x : nan,     hp ? head.pose.position.y : nan,
				    hp ? head.pose.position.z : nan,     hq ? head.pose.orientation.x : nan,
				    hq ? head.pose.orientation.y : nan,  hq ? head.pose.orientation.z : nan,
				    hq ? head.pose.orientation.w : nan,  anchor.initialized ? target.x : nan,
				    anchor.initialized ? target.y : nan, anchor.initialized ? target.z : nan,
				    app.controller_inputs[h].trigger};
				for (float value : tail)
					fprintf(capture.samples, ",%.7g", value);
				fprintf(
				    capture.samples, ",%d,%d,%.7g,%.7g,%.7g,%.7g\n", app.controller_inputs[h].primary,
				    app.controller_inputs[h].secondary, anchor.initialized ? look_target.x : NAN,
				    anchor.initialized ? look_target.y : NAN, anchor.initialized ? look_target.z : NAN,
				    usable && anchor.initialized ? look_error_deg : NAN);
				if (h == hand && kind == 0 && usable && !state.paused &&
				    state.phase == controller_survey_phase::hold) {
					auto &counts = capture.counts[state.trial];
					counts[0]++;
					counts[1] += sample.active;
					counts[2] += pv;
					counts[3] += (flags & XR_SPACE_LOCATION_POSITION_TRACKED_BIT) != 0;
				}
			}
		}
		if (ferror(capture.samples) || (event && fflush(capture.samples) != 0))
			throw std::runtime_error("controller survey sample write failed");
	}
	if (complete && capture.samples && !capture.close())
		throw std::runtime_error("controller survey could not finish writing its capture");

	const auto flags = app.controller_pose_flags[hand][0];
	const bool valid = (flags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
	const bool tracked = (flags & XR_SPACE_LOCATION_POSITION_TRACKED_BIT) != 0;
	const simd_float4 white = make_float4(.9f, .95f, 1, 1);
	const simd_float4 gold = make_float4(1, .75f, .1f, 1);
	const simd_float4 green = make_float4(.2f, 1, .4f, 1);
	const bool near =
	    valid && anchor.initialized &&
	    simd_distance(xr_position(app.controller_samples[hand][0].location.pose.position), target) < .12f;
	if (!complete && anchor.initialized) {
		// Keep a clearly visible solid target box as well as its enclosing outline.
		app.frame_instances.push_back(
		    {basis_model(target, anchor.right, anchor.up, -anchor.forward, make_float3(.045f, .045f, .045f)),
		     near ? green : gold});
		// The enclosing outline remains visible around the actual controller marker.
		for (int a = -1; a <= 1; a += 2) {
			for (int b = -1; b <= 1; b += 2) {
				for (int axis = 0; axis < 3; ++axis) {
					simd_float3 offset = axis == 0   ? make_float3(0, a * .05f, b * .05f)
					                     : axis == 1 ? make_float3(a * .05f, 0, b * .05f)
					                                 : make_float3(a * .05f, b * .05f, 0);
					simd_float3 scale = axis == 0   ? make_float3(.10f, .007f, .007f)
					                    : axis == 1 ? make_float3(.007f, .10f, .007f)
					                                : make_float3(.007f, .007f, .10f);
					app.frame_instances.push_back(
					    {basis_model(target + offset.x * anchor.right + offset.y * anchor.up -
					                     offset.z * anchor.forward,
					                 anchor.right, anchor.up, -anchor.forward, scale),
					     near ? green : gold});
				}
			}
		}
	}
	if (!complete && anchor.initialized) {
		const auto blue = make_float4(.15f, .55f, 1.f, 1.f);
		app.frame_instances.push_back({basis_model(look_target, anchor.right, anchor.up, -anchor.forward,
		                                           make_float3(.070f, .009f, .009f)),
		                               blue});
		app.frame_instances.push_back({basis_model(look_target, anchor.right, anchor.up, -anchor.forward,
		                                           make_float3(.009f, .070f, .009f)),
		                               blue});
	}
	diagnostic_scene panel;
	panel.origin = xr_position(head_pose.position);
	panel.right = rotate_vector(head_pose.orientation, make_float3(1, 0, 0));
	panel.up = rotate_vector(head_pose.orientation, make_float3(0, 1, 0));
	panel.forward = rotate_vector(head_pose.orientation, make_float3(0, 0, -1));
	char title[48], status[48];
	snprintf(title, sizeof(title), "%s HAND %zu OF 14", hand == 0 ? "LEFT" : "RIGHT", state.pose_index() + 1);
	snprintf(status, sizeof(status), "%s %s",
	         tracked ? "TRACKED"
	         : valid ? "ESTIMATED"
	                 : "POSITION LOST",
	         near ? "AT TARGET" : "");
	const char *instruction = returning ? "RETURN HAND TO FRONT" : pose.instruction;
	char timer[48];
	snprintf(timer, sizeof(timer), "%s %d",
	         state.phase == controller_survey_phase::move ? "MOVE"
	         : returning                                  ? "RETURN"
	                                                      : "HOLD",
	         (int)ceil(std::max(0.0, state.duration() - state.elapsed)));
	add_world_text(panel, 0, .22f, .85f, .003f, complete ? "SURVEY COMPLETE" : title, white);
	add_world_text(panel, 0, .16f, .85f, .003f, complete ? "TRIGGER TO FINISH" : instruction, gold);
	add_world_text(panel, 0, .10f, .85f, .003f,
	               complete       ? "DATA SAVED"
	               : !usable      ? "WAIT FOR FOCUS AND HEAD TRACKING"
	               : state.paused ? "PAUSED"
	               : state.phase == controller_survey_phase::ready
	                   ? (facing_forward ? "TRIGGER TO START" : "LOOK AT BLUE CROSS TO START")
	                   : timer,
	               white);
	add_world_text(panel, 0, .04f, .85f, .003f, complete ? "THANK YOU" : status, tracked ? green : gold);
	if (!complete) {
		add_world_text(panel, 0, -.03f, .85f, .0025f, "FACE 1 PAUSE  FACE 2 SKIP", white);
		add_world_text(panel, 0, -.08f, .85f, .0025f, "OPTIONS HOLD RESET  OTHER HAND IN VIEW", white);
		add_world_text(panel, 0, -.13f, .85f, .0025f,
		               state.phase == controller_survey_phase::ready ? "GLANCE AT TARGET THEN LOOK FORWARD"
		               : state.pose_index() == 13                    ? "TURN HEAD SLOWLY"
		                                                             : "LOOK AT BLUE CROSS",
		               white);
		auto direction = [&](simd_float3 world, float row, const char *label, simd_float4 color) {
			const simd_float3 delta = world - panel.origin;
			const float side = simd_dot(delta, panel.right);
			const float front = simd_dot(delta, panel.forward);
			const float up = simd_dot(delta, panel.up);
			const char *arrow = front < 0 || fabsf(side) > .5f * front ? (side < 0 ? "LEFT" : "RIGHT")
			                    : up > .3f * front                     ? "UP"
			                    : up < -.3f * front                    ? "DOWN"
			                                                           : "AHEAD";
			char text[48];
			snprintf(text, sizeof(text), "%s %s", label, arrow);
			add_world_text(panel, 0, row, .85f, .0025f, text, color);
		};
		if (anchor.initialized) {
			direction(look_target, -.18f, "LOOK", make_float4(.15f, .55f, 1.f, 1.f));
			direction(target, -.37f, "HAND TARGET", gold);
		}
		add_world_text(panel, 0, -.32f, .85f, .0025f, "TOP VIEW", white);
		// Top-down inset remains visible when a target is behind the wearer.
		add_world_box(panel, 0, -.23f, .85f, make_float3(.016f, .016f, .006f), white);
		add_world_box(panel, x * .22f, -.23f + z * .22f, .85f, make_float3(.012f, .012f, .006f), gold);
	}
	app.frame_instances.insert(app.frame_instances.end(), panel.world_instances.begin(),
	                           panel.world_instances.end());
}

/*
 * --animate adds moving objects, positioned for each frame's
 * predicted display time. Timewarp corrects head motion but not object motion,
 * so these show repeated or late application frames as stalls and jumps.
 */
static void
append_animated_objects(application &app, XrTime predicted_display_time)
{
	if (!app.animate || !app.scene.initialized) {
		return;
	}
	const diagnostic_scene &scene = app.scene;
	const double t_s = (double)predicted_display_time * 1e-9;

	// Eight boxes orbiting at eye height, 1.6 m away, at one radian per second.
	const double orbit = fmod(t_s, 2.0 * M_PI);
	for (int i = 0; i < 8; i++) {
		const float angle = (float)(orbit + i * M_PI / 4.0);
		const simd_float3 position =
		    scene.origin + 1.6f * (cosf(angle) * scene.forward + sinf(angle) * scene.right);
		const simd_float4 color = make_float4(1.0f, 0.25f + 0.09f * i, 0.15f, 1.0f);
		app.frame_instances.push_back(
		    {basis_model(position, scene.right, scene.up, -scene.forward, make_float3(0.12f, 0.12f, 0.12f)),
		     color});
	}

	// A white box swinging 0.6 m each side, 1.2 m ahead, every 1.5 s: up to 2.5 m/s.
	const float swing = 0.6f * (float)sin(fmod(t_s, 1.5) * 2.0 * M_PI / 1.5);
	const simd_float3 swing_position = scene.origin + 1.2f * scene.forward + swing * scene.right;
	app.frame_instances.push_back(
	    {basis_model(swing_position, scene.right, scene.up, -scene.forward, make_float3(0.08f, 0.08f, 0.08f)),
	     make_float4(1.0f, 1.0f, 1.0f, 1.0f)});
}

#include "psvr2_eye_setup.h"

static void
render_views(application &app, XrTime predicted_display_time)
{
	const XrPosef head_pose = head_pose_for_frame(app, predicted_display_time);
	if (!app.scene.initialized) {
		initialize_scene(app.scene, head_pose);
	}
	if (app.eye_setup.mode != eye_setup_mode::none) {
		app.frame_instances.clear();
		render_eye_setup(app, predicted_display_time, head_pose);
	} else if (!app.controller_survey.directory.empty()) {
		app.frame_instances.clear();
		append_controller_markers(app, predicted_display_time);
		append_controller_survey(app, predicted_display_time, head_pose);
	} else if (app.gaze_calibrate) {
		app.frame_instances.clear();
		update_gaze_calibration(app, predicted_display_time, head_pose);
	} else {
		app.frame_instances = app.scene.world_instances;
		append_head_locked_cross(app.frame_instances, head_pose);
		append_gaze_marker(app, predicted_display_time);
		append_controller_markers(app, predicted_display_time);
		append_controller_input_panels(app, head_pose);
		append_animated_objects(app, predicted_display_time);
	}
	if (app.frame_instances.size() > app.renderer.max_instances) {
		fatal("diagnostic scene exceeded Metal instance buffer capacity");
	}
	memcpy([app.renderer.instance_buffer contents], app.frame_instances.data(),
	       app.frame_instances.size() * sizeof(instance_data));

	if (app.standard_eye_foveation) {
		/*
		 * Refresh runtime-owned gaze and fetch the current Metal maps before
		 * encoding this frame. No XR_EXT_eye_gaze_interaction action exists in
		 * this path.
		 */
		update_standard_foveation(app, false);
	}

	std::vector<uint32_t> image_indices(app.swapchains.size(), 0);
	std::vector<uint32_t> depth_image_indices(app.swapchains.size(), 0);
	for (size_t i = 0; i < app.swapchains.size(); ++i) {
		XrSwapchainImageAcquireInfo acquire_info =
		    xr_struct<XrSwapchainImageAcquireInfo>(XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO);
		check_xr(app.xr.acquire_swapchain_image(app.swapchains[i].handle, &acquire_info, &image_indices[i]),
		         "xrAcquireSwapchainImage");
		XrSwapchainImageWaitInfo wait_info =
		    xr_struct<XrSwapchainImageWaitInfo>(XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO);
		wait_info.timeout = XR_INFINITE_DURATION;
		check_xr(app.xr.wait_swapchain_image(app.swapchains[i].handle, &wait_info), "xrWaitSwapchainImage");

		if (app.submit_depth_layer) {
			check_xr(app.xr.acquire_swapchain_image(app.swapchains[i].depth_handle, &acquire_info,
			                                        &depth_image_indices[i]),
			         "xrAcquireSwapchainImage(depth)");
			check_xr(app.xr.wait_swapchain_image(app.swapchains[i].depth_handle, &wait_info),
			         "xrWaitSwapchainImage(depth)");
		}
	}

	float foveation_yaw_deg = app.last_foveation_yaw_deg;
	float foveation_pitch_deg = app.last_foveation_pitch_deg;
	if (app.gaze_foveation) {
		float current_yaw_deg = 0.0f;
		float current_pitch_deg = 0.0f;
		if (locate_gaze_relative_to_view(app, predicted_display_time, &current_yaw_deg, &current_pitch_deg)) {
			app.last_foveation_yaw_deg = current_yaw_deg;
			app.last_foveation_pitch_deg = current_pitch_deg;
			app.last_foveation_gaze_valid = true;
			foveation_yaw_deg = current_yaw_deg;
			foveation_pitch_deg = current_pitch_deg;
		} else if (!app.last_foveation_gaze_valid) {
			foveation_yaw_deg = 0.0f;
			foveation_pitch_deg = 0.0f;
		}
	}

	id<MTLCommandBuffer> command_buffer = [app.command_queue commandBuffer];
	if (command_buffer == nil) {
		fatal("could not allocate Metal scene command buffer");
	}
	id<MTLCommandBuffer> resolve_command_buffer = nil;
	if (app.gaze_foveation) {
		resolve_command_buffer = [app.command_queue commandBuffer];
		if (resolve_command_buffer == nil) {
			fatal("could not allocate Metal foveation resolve command buffer");
		}
	}

	for (size_t i = 0; i < app.swapchains.size(); ++i) {
		view_swapchain &swapchain = app.swapchains[i];
		if (image_indices[i] >= swapchain.images.size()) {
			fatal("OpenXR returned an out-of-range swapchain image index");
		}
		id<MTLTexture> color_texture = (__bridge id<MTLTexture>)swapchain.images[image_indices[i]].texture;
		if (color_texture == nil) {
			fatal("OpenXR returned a nil Metal swapchain texture");
		}

		if (app.gaze_foveation) {
			(void)update_gaze_foveation_map(app, i, predicted_display_time, foveation_yaw_deg,
			                                foveation_pitch_deg);
		}

		MTLRenderPassDescriptor *render_pass = [MTLRenderPassDescriptor renderPassDescriptor];
		render_pass.colorAttachments[0].texture =
		    app.gaze_foveation ? swapchain.foveation_color_texture : color_texture;
		render_pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		render_pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		render_pass.colorAttachments[0].clearColor =
		    (app.submit_passthrough || app.blend_mode == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND)
		        ? MTLClearColorMake(0.0, 0.0, 0.0, 0.0)
		        : MTLClearColorMake(0.012, 0.018, 0.024, 1.0);
		id<MTLTexture> depth_texture =
		    app.gaze_foveation ? swapchain.foveation_depth_texture : swapchain.depth_texture;
		if (app.submit_depth_layer) {
			if (depth_image_indices[i] >= swapchain.depth_images.size()) {
				fatal("OpenXR returned an out-of-range depth swapchain image index");
			}
			depth_texture = (__bridge id<MTLTexture>)swapchain.depth_images[depth_image_indices[i]].texture;
			if (depth_texture == nil) {
				fatal("OpenXR returned a nil Metal depth swapchain texture");
			}
		}
		if (app.standard_foveation) {
			if (swapchain.standard_foveation_rate_map == nil) {
				fatal("standard foveation render requested without a runtime Metal rate map");
			}
			render_pass.rasterizationRateMap = swapchain.standard_foveation_rate_map;
		} else if (app.gaze_foveation || app.unity_rate_map) {
			render_pass.rasterizationRateMap = swapchain.foveation_rate_map;
		}
		render_pass.depthAttachment.texture = depth_texture;
		render_pass.depthAttachment.loadAction = MTLLoadActionClear;
		render_pass.depthAttachment.storeAction =
		    app.submit_depth_layer ? MTLStoreActionStore : MTLStoreActionDontCare;
		render_pass.depthAttachment.clearDepth = 1.0;

		// Repeat complete cleared passes so depth rejection cannot eliminate the load.
		static const int stress_passes = [] {
			const char *value = getenv("PSVR2_TEST_GPU_PASSES");
			const int passes = value ? std::clamp(atoi(value), 1, 64) : 1;
			fprintf(stderr, "psvr2-openxr-test: stress GPU passes per eye=%d\n", passes);
			return passes;
		}();
		static const size_t instance_limit = [] {
			const char *value = getenv("PSVR2_TEST_MAX_INSTANCES");
			const size_t limit = value ? (size_t)std::clamp(atoi(value), 1, 10000) : 10000;
			fprintf(stderr, "psvr2-openxr-test: stress instance limit=%zu\n", limit);
			return limit;
		}();
		for (int pass = 0; pass < stress_passes; ++pass) {
			id<MTLRenderCommandEncoder> encoder =
			    [command_buffer renderCommandEncoderWithDescriptor:render_pass];
			if (encoder == nil) {
				fatal("could not create Metal render command encoder");
			}
			[encoder setRenderPipelineState:app.renderer.pipeline];
			[encoder setDepthStencilState:app.renderer.depth_state];
			[encoder setCullMode:MTLCullModeNone];
			[encoder setViewport:MTLViewport{0.0, 0.0, (double)swapchain.width, (double)swapchain.height,
			                                 0.0, 1.0}];
			[encoder setVertexBuffer:app.renderer.cube_vertex_buffer offset:0 atIndex:0];
			[encoder setVertexBuffer:app.renderer.instance_buffer offset:0 atIndex:1];
			const matrix_float4x4 projection = projection_matrix(app.views[i].fov, 0.05f, 100.0f);
			const matrix_float4x4 view = view_matrix(app.views[i].pose);
			const matrix_float4x4 view_projection = simd_mul(projection, view);
			[encoder setVertexBytes:&view_projection length:sizeof(view_projection) atIndex:2];
			const size_t vertices = sizeof(k_cube_vertices) / sizeof(k_cube_vertices[0]);
			auto [target_start, target_count] = app.eye_setup.clarity_targets[i < 2 ? i : 0];
			const size_t shared_count =
			    target_count == 0 ? app.frame_instances.size() : app.eye_setup.clarity_targets[0].first;
			[encoder drawPrimitives:MTLPrimitiveTypeTriangle
			            vertexStart:0
			            vertexCount:vertices
			          instanceCount:std::min(shared_count, instance_limit)];
			if (target_count != 0) {
				[encoder setVertexBufferOffset:target_start * sizeof(instance_data) atIndex:1];
				[encoder drawPrimitives:MTLPrimitiveTypeTriangle
				                vertexStart:0
				                vertexCount:vertices
				              instanceCount:target_count];
			}
			[encoder endEncoding];
		}

		if (app.gaze_foveation) {
			encode_gaze_foveation_resolve(app, swapchain, resolve_command_buffer, color_texture);
		}
	}
	if (app.standard_foveation) {
		const char *timing_label = app.standard_eye_foveation ? "fb-meta-eye-foveated" : "fb-foveated";
		[command_buffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
		  record_gpu_timing(g_gpu_timing_foveated_standard, timing_label, completed);
		}];
		[command_buffer commit];
	} else if (app.gaze_foveation) {
		[command_buffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
		  record_gpu_timing(g_gpu_timing_foveated_scene, "foveated-scene", completed);
		}];
		[resolve_command_buffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
		  record_gpu_timing(g_gpu_timing_foveated_resolve, "foveated-resolve", completed);
		}];
		[command_buffer commit];
		[resolve_command_buffer commit];
	} else {
		const char *timing_label = app.unity_rate_map ? "unity-rate-map" : "normal";
		[command_buffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
		  record_gpu_timing(g_gpu_timing_normal, timing_label, completed);
		}];
		[command_buffer commit];
	}

	for (view_swapchain &swapchain : app.swapchains) {
		XrSwapchainImageReleaseInfo release_info =
		    xr_struct<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
		check_xr(app.xr.release_swapchain_image(swapchain.handle, &release_info), "xrReleaseSwapchainImage");
		if (app.submit_depth_layer) {
			check_xr(app.xr.release_swapchain_image(swapchain.depth_handle, &release_info),
			         "xrReleaseSwapchainImage(depth)");
		}
	}
}

// Calibration is enabled only by the external lens-image runner.
static float
calibration_hz()
{
	const char *value = getenv("PSVR2_TEST_CALIBRATION_HZ");
	if (value == nullptr)
		return 0.0f;
	if (strcmp(value, "90") == 0)
		return 90.0f;
	if (strcmp(value, "120") == 0)
		return 120.0f;
	fatal("PSVR2_TEST_CALIBRATION_HZ must be 90 or 120");
}

static bool
poll_events(application &app)
{
	XrEventDataBuffer event = xr_struct<XrEventDataBuffer>(XR_TYPE_EVENT_DATA_BUFFER);
	while (app.xr.poll_event(app.instance, &event) == XR_SUCCESS) {
		switch (event.type) {
		case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
			const XrEventDataSessionStateChanged *state_changed =
			    reinterpret_cast<const XrEventDataSessionStateChanged *>(&event);
			app.session_state = state_changed->state;
			if (state_changed->state == XR_SESSION_STATE_READY && !app.session_running) {
				if (app.xr.request_refresh != nullptr && app.controller_survey.directory.empty()) {
					const auto before = std::chrono::steady_clock::now();
					const float requested = calibration_hz() > 0 ? calibration_hz() : 90.0f;
					check_xr(app.xr.request_refresh(app.session, requested),
					         "xrRequestDisplayRefreshRateFB(before begin)");
					const auto elapsed =
					    std::chrono::duration<double>(std::chrono::steady_clock::now() - before)
					        .count();
					float current = 0;
					check_xr(app.xr.get_refresh(app.session, &current),
					         "xrGetDisplayRefreshRateFB(before begin)");
					if (fabsf(current - requested) > 0.5f || elapsed >= 5.0) {
						fatal(
						    "idle refresh request failed or waited for the inactive "
						    "compositor");
					}
					fprintf(stderr,
					        "psvr2-openxr-test: refresh before begin verified %.3f Hz in %.3f s\n",
					        current, elapsed);
				}
				XrSessionBeginInfo begin_info =
				    xr_struct<XrSessionBeginInfo>(XR_TYPE_SESSION_BEGIN_INFO);
				begin_info.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
				check_xr(app.xr.begin_session(app.session, &begin_info), "xrBeginSession");
				app.session_running = true;
				fprintf(stderr, "psvr2-openxr-test: session running; Ctrl-C to quit\n");
			} else if (state_changed->state == XR_SESSION_STATE_STOPPING && app.session_running) {
				check_xr(app.xr.end_session(app.session), "xrEndSession");
				app.session_running = false;
			} else if (state_changed->state == XR_SESSION_STATE_EXITING ||
			           state_changed->state == XR_SESSION_STATE_LOSS_PENDING) {
				return false;
			}
			break;
		}
		case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING:
			if (!app.controller_survey.directory.empty()) {
				auto &state = app.controller_survey.state;
				if (state.phase != controller_survey_phase::complete) {
					state.reset_reference();
					app.survey_anchor.initialized = false;
					struct timespec now
					{
					};
					clock_gettime(CLOCK_UPTIME_RAW, &now);
					const auto *change =
					    reinterpret_cast<const XrEventDataReferenceSpaceChangePending *>(&event);
					app.controller_survey.event(now.tv_sec * int64_t{1000000000} + now.tv_nsec,
					                            change->changeTime, "reference_space_changed");
				}
			}
			break;
		case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING: return false;
		default: break;
		}
		xr_reset(event, XR_TYPE_EVENT_DATA_BUFFER);
	}
	return true;
}

/*
 * --lens-images: each eye's image is drawn once, scaled to its swapchain, and
 * copied into every frame. The projection views carry each eye's located pose
 * and field of view as usual, so the image covers that eye's render field of
 * view exactly as a game's frame would (tools/psvr2_lens_rings.py in
 * macos-wine-xr draws PS VR2 lens rings this way).
 */
static void
load_lens_textures(application &app)
{
	const bool bgra =
	    app.color_format == MTLPixelFormatBGRA8Unorm || app.color_format == MTLPixelFormatBGRA8Unorm_sRGB;
	for (size_t i = 0; i < app.swapchains.size() && i < app.lens_image_paths.size(); ++i) {
		const view_swapchain &swapchain = app.swapchains[i];
		NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:app.lens_image_paths[i].c_str()]];
		CGImageSourceRef source = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
		CGImageRef image = source ? CGImageSourceCreateImageAtIndex(source, 0, nullptr) : nullptr;
		if (source)
			CFRelease(source);
		if (!image)
			fatal(("could not read lens image " + app.lens_image_paths[i]).c_str());

		const size_t width = swapchain.width, height = swapchain.height, stride = width * 4;
		std::vector<uint8_t> pixels(stride * height);
		CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
		const uint32_t info =
		    bgra ? (uint32_t(kCGImageAlphaPremultipliedFirst) | uint32_t(kCGBitmapByteOrder32Little))
		         : (uint32_t(kCGImageAlphaPremultipliedLast) | uint32_t(kCGBitmapByteOrder32Big));
		CGContextRef context = CGBitmapContextCreate(pixels.data(), width, height, 8, stride, space, info);
		CGColorSpaceRelease(space);
		if (!context)
			fatal("could not create a bitmap context for the lens image");
		CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
		CGContextDrawImage(context, CGRectMake(0, 0, (CGFloat)width, (CGFloat)height), image);
		CGContextRelease(context);
		CGImageRelease(image);

		MTLTextureDescriptor *descriptor =
		    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:app.color_format
		                                                       width:width
		                                                      height:height
		                                                   mipmapped:NO];
		descriptor.usage = MTLTextureUsageShaderRead;
		descriptor.storageMode = MTLStorageModeShared;
		id<MTLTexture> texture = [[app.command_queue device] newTextureWithDescriptor:descriptor];
		[texture replaceRegion:MTLRegionMake2D(0, 0, width, height)
		           mipmapLevel:0
		             withBytes:pixels.data()
		           bytesPerRow:stride];
		app.lens_textures.push_back(texture);
		fprintf(stderr, "psvr2-openxr-test: view %zu shows %s at %zux%zu\n", i, app.lens_image_paths[i].c_str(),
		        width, height);
	}
}

/*
 * --bit-depth-image: both textures go through the same FP16 swapchain and the
 * same compositor output. Only the source differs, so a visible difference
 * means the output carries more than 8 bits. The chart is placed in tangent
 * space around straight ahead, with the same angular size in each direction.
 */
static void
load_bit_depth_textures(application &app)
{
	NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:app.bit_depth_path.c_str()]];
	CGImageSourceRef source = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
	CGImageRef image = source ? CGImageSourceCreateImageAtIndex(source, 0, nullptr) : nullptr;
	if (source)
		CFRelease(source);
	if (!image)
		fatal("could not read --bit-depth-image");
	const size_t pw = CGImageGetWidth(image), ph = CGImageGetHeight(image);
	std::vector<uint16_t> photo(pw * ph * 4);
	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CGContextRef context =
	    CGBitmapContextCreate(photo.data(), pw, ph, 16, pw * 8, space,
	                          uint32_t(kCGImageAlphaPremultipliedLast) | uint32_t(kCGBitmapByteOrder16Little));
	CGColorSpaceRelease(space);
	if (!context)
		fatal("could not create a 16-bit context for --bit-depth-image");
	CGContextDrawImage(context, CGRectMake(0, 0, (CGFloat)pw, (CGFloat)ph), image);
	CGContextRelease(context);
	CGImageRelease(image);

	const float half_width = 0.4f; // Tangent, about 44 degrees across.
	const float half_height = half_width * (float)ph / (float)pw / 0.6f;
	const float starts[4] = {0.0f, 0.03f, 0.08f, 0.40f};
	const float spans[4] = {1.0f, 0.04f, 0.04f, 0.04f};
	for (size_t i = 0; i < app.swapchains.size(); ++i) {
		const size_t width = app.swapchains[i].width, height = app.swapchains[i].height;
		const XrFovf &fov = app.views[i].fov;
		const float left = tanf(fov.angleLeft), right = tanf(fov.angleRight);
		const float up = tanf(fov.angleUp), down = tanf(fov.angleDown);
		for (int fine = 0; fine < 2; ++fine) {
			std::vector<__fp16> pixels(width * height * 4, (__fp16)0.0f);
			for (size_t y = 0; y < height; ++y) {
				const float ty = up + ((float)y + 0.5f) / (float)height * (down - up);
				const float v = 0.5f - ty / (2.0f * half_height);
				for (size_t x = 0; x < width; ++x) {
					__fp16 *out = &pixels[(y * width + x) * 4];
					out[3] = 1.0f;
					const float tx = left + ((float)x + 0.5f) / (float)width * (right - left);
					const float u = 0.5f + tx / (2.0f * half_width);
					if (u < 0 || u >= 1 || v < 0 || v >= 1)
						continue;
					float code[3] = {};
					if (v < 0.6f) {
						const size_t sx = std::min(pw - 1, (size_t)(u * (float)pw));
						const size_t sy = std::min(ph - 1, (size_t)(v / 0.6f * (float)ph));
						for (int c = 0; c < 3; ++c)
							code[c] = (float)photo[(sy * pw + sx) * 4 + c] / 65535.0f;
					} else {
						const float band = (v - 0.6f) / 0.1f;
						const int index = std::min((int)band, 3);
						if (band - (float)index < 0.15f)
							continue;
						code[0] = code[1] = code[2] = starts[index] + u * spans[index];
					}
					for (int c = 0; c < 3; ++c) {
						const float value = fine ? code[c] : roundf(code[c] * 255.0f) / 255.0f;
						out[c] = (__fp16)(value <= 0.04045f ? value / 12.92f
						                                    : powf((value + 0.055f) / 1.055f, 2.4f));
					}
				}
			}
			MTLTextureDescriptor *descriptor =
			    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
			                                                       width:width
			                                                      height:height
			                                                   mipmapped:NO];
			descriptor.storageMode = MTLStorageModeShared;
			id<MTLTexture> texture = [[app.command_queue device] newTextureWithDescriptor:descriptor];
			[texture replaceRegion:MTLRegionMake2D(0, 0, width, height)
			           mipmapLevel:0
			             withBytes:pixels.data()
			           bytesPerRow:width * 8];
			app.bit_depth_textures[fine].push_back(texture);
		}
	}
	fprintf(stderr, "psvr2-openxr-test: showing the 8-bit source\n");
}

static void
render_lens_images(application &app)
{
	if (!app.bit_depth_path.empty() && app.bit_depth_textures[0].empty())
		load_bit_depth_textures(app);
	const std::vector<id<MTLTexture>> &textures =
	    app.bit_depth_path.empty() ? app.lens_textures : app.bit_depth_textures[app.bit_depth_fine ? 1 : 0];
	std::vector<uint32_t> image_indices(app.swapchains.size(), 0);
	id<MTLCommandBuffer> command_buffer = [app.command_queue commandBuffer];
	id<MTLBlitCommandEncoder> blit = nil;
	for (size_t i = 0; i < app.swapchains.size(); ++i) {
		XrSwapchainImageAcquireInfo acquire_info =
		    xr_struct<XrSwapchainImageAcquireInfo>(XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO);
		check_xr(app.xr.acquire_swapchain_image(app.swapchains[i].handle, &acquire_info, &image_indices[i]),
		         "xrAcquireSwapchainImage");
		XrSwapchainImageWaitInfo wait_info =
		    xr_struct<XrSwapchainImageWaitInfo>(XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO);
		wait_info.timeout = XR_INFINITE_DURATION;
		check_xr(app.xr.wait_swapchain_image(app.swapchains[i].handle, &wait_info), "xrWaitSwapchainImage");
		if (blit == nil)
			blit = [command_buffer blitCommandEncoder];
		id<MTLTexture> target = (__bridge id<MTLTexture>)app.swapchains[i].images[image_indices[i]].texture;
		[blit copyFromTexture:textures[i] toTexture:target];
	}
	[blit endEncoding];
	[command_buffer commit];
	for (view_swapchain &swapchain : app.swapchains) {
		XrSwapchainImageReleaseInfo release_info =
		    xr_struct<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
		check_xr(app.xr.release_swapchain_image(swapchain.handle, &release_info), "xrReleaseSwapchainImage");
	}
}

static void
render_frame(application &app)
{
	XrFrameWaitInfo wait_info = xr_struct<XrFrameWaitInfo>(XR_TYPE_FRAME_WAIT_INFO);
	XrFrameState frame_state = xr_struct<XrFrameState>(XR_TYPE_FRAME_STATE);
	check_xr(app.xr.wait_frame(app.session, &wait_info, &frame_state), "xrWaitFrame");
	XrFrameBeginInfo begin_info = xr_struct<XrFrameBeginInfo>(XR_TYPE_FRAME_BEGIN_INFO);
	check_xr(app.xr.begin_frame(app.session, &begin_info), "xrBeginFrame");

	bool submit_projection = false;
	XrCompositionLayerProjection layer =
	    xr_struct<XrCompositionLayerProjection>(XR_TYPE_COMPOSITION_LAYER_PROJECTION);
	if (frame_state.shouldRender == XR_TRUE) {
		XrViewLocateInfo locate_info = xr_struct<XrViewLocateInfo>(XR_TYPE_VIEW_LOCATE_INFO);
		locate_info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
		locate_info.displayTime = frame_state.predictedDisplayTime;
		locate_info.space = app.app_space;
		XrViewState view_state = xr_struct<XrViewState>(XR_TYPE_VIEW_STATE);
		uint32_t view_count = 0;
		check_xr(app.xr.locate_views(app.session, &locate_info, &view_state, (uint32_t)app.views.size(),
		                             &view_count, app.views.data()),
		         "xrLocateViews");
		const XrViewStateFlags required =
		    XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
		if (view_count == app.views.size() && (view_state.viewStateFlags & required) == required) {
			const bool frozen_resubmit = app.freeze_updates && app.have_frozen_views &&
			                             app.frozen_views.size() == app.views.size();
			const bool sparse_frame =
			    !frozen_resubmit && app.fb_sparse_check && app.fb_sparse_have_image &&
			    (app.fb_sparse_frame++ % 2) == 1;
			if (frozen_resubmit) {
				// Resubmit the last rendered swapchain + depth image with its original pose
				// without acquiring or rendering a new frame. Keeping xrWaitFrame/xrBeginFrame/
				// xrEndFrame active prevents Monado/macOS from treating the client as hung.
			} else if (sparse_frame) {
				apply_fb_sparse_alternate(app);
			} else {
				if (app.fb_sparse_check && !app.standard_eye_foveation) {
					// Restore the render state undone by the previous sparse frame.
					update_standard_foveation(app, app.fb_sparse_frame < 12);
				}
				@autoreleasepool {
					if (!app.lens_textures.empty() || !app.bit_depth_path.empty()) {
						render_lens_images(app);
					} else {
						render_views(app, frame_state.predictedDisplayTime);
					}
				}
				app.fb_sparse_have_image = true;
				app.frozen_views = app.views;
				app.have_frozen_views = true;
			}
			const std::vector<XrView> &submitted_views = frozen_resubmit ? app.frozen_views : app.views;
			for (size_t i = 0; i < app.projection_views.size(); ++i) {
				XrCompositionLayerProjectionView &projection_view = app.projection_views[i];
				xr_reset(projection_view, XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW);
				projection_view.pose = submitted_views[i].pose;
				projection_view.fov = submitted_views[i].fov;
				projection_view.subImage.swapchain = app.swapchains[i].handle;
				projection_view.subImage.imageRect.offset = {0, 0};
				projection_view.subImage.imageRect.extent = {(int32_t)app.swapchains[i].width,
				                                             (int32_t)app.swapchains[i].height};
				projection_view.subImage.imageArrayIndex = 0;

				if (app.submit_depth_layer) {
					XrCompositionLayerDepthInfoKHR &depth_info = app.depth_infos[i];
					xr_reset(depth_info, XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR);
					depth_info.subImage.swapchain = app.swapchains[i].depth_handle;
					depth_info.subImage.imageRect.offset = {0, 0};
					depth_info.subImage.imageRect.extent = {(int32_t)app.swapchains[i].width,
					                                        (int32_t)app.swapchains[i].height};
					depth_info.subImage.imageArrayIndex = 0;
					depth_info.minDepth = 0.0f;
					depth_info.maxDepth = 1.0f;
					depth_info.nearZ = 0.05f;
					depth_info.farZ = 100.0f;
					projection_view.next = &depth_info;
				}
			}
			layer.space = app.app_space;
			layer.viewCount = (uint32_t)app.projection_views.size();
			layer.views = app.projection_views.data();
			if (app.submit_passthrough || app.blend_mode == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) {
				layer.layerFlags |= XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
			}
			submit_projection = !app.passthrough_only;
		}
	}

	XrCompositionLayerPassthroughFB passthrough_layer =
	    xr_struct<XrCompositionLayerPassthroughFB>(XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB);
	passthrough_layer.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
	passthrough_layer.space = XR_NULL_HANDLE;
	passthrough_layer.layerHandle = app.passthrough_layer;

	const XrCompositionLayerBaseHeader *layers[2] = {};
	uint32_t layer_count = 0;
	if (app.submit_passthrough) {
		layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&passthrough_layer);
	}
	if (submit_projection) {
		layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer);
	}

	if (app.eye_setup.mode == eye_setup_mode::lens && !submit_projection &&
	    frame_state.predictedDisplayTime - app.eye_setup.last_report >= 250000000) {
		app.eye_setup.fit_reading = {};
		report_eye_setup(app, "waiting");
		app.eye_setup.last_report = frame_state.predictedDisplayTime;
	}

	XrFrameEndInfo end_info = xr_struct<XrFrameEndInfo>(XR_TYPE_FRAME_END_INFO);
	end_info.displayTime = frame_state.predictedDisplayTime;
	end_info.environmentBlendMode = app.blend_mode;
	end_info.layerCount = layer_count;
	end_info.layers = layer_count > 0 ? layers : nullptr;
	// Controlled application scheduling stalls, independent of the presenter.
	static uint64_t stress_frame = 0;
	static const int delay_us = [] {
		const char *value = getenv("PSVR2_TEST_CPU_DELAY_US");
		return value ? std::clamp(atoi(value), 0, 100000) : 0;
	}();
	if (++stress_frame % 90 == 0 && delay_us > 0 && app.controller_survey.directory.empty()) {
		fprintf(stderr, "psvr2-openxr-test: stress CPU delay frame=%llu us=%d\n",
		        (unsigned long long)stress_frame, delay_us);
		usleep((useconds_t)delay_us);
	}
	check_xr(app.xr.end_frame(app.session, &end_info), "xrEndFrame");
	if (const float requested = calibration_hz(); requested > 0) {
		static bool reported = false;
		if (app.lens_textures.size() != 2)
			fatal("Calibration mode requires --lens-images");
		if (submit_projection && !reported) {
			float current = 0;
			check_xr(app.xr.get_refresh(app.session, &current), "xrGetDisplayRefreshRateFB(calibration)");
			if (fabsf(current - requested) > 0.5f)
				fatal("Calibration refresh changed");
			printf("{\"event\":\"xr-submitted\",\"refreshHz\":%.3f,\"format\":%llu}\n",
			       current, (unsigned long long)app.color_format);
			fflush(stdout);
			reported = true;
		} else if (reported && !submit_projection) {
			fatal("Calibration projection lost tracking or visibility");
		}
		return;
	}
	if (!app.controller_survey.directory.empty() || app.target_fps > 0.0f || app.freeze_updates)
		return; // Keep survey, throttled-FPS and frozen refresh/load stable.
	if (app.xr.request_refresh != nullptr && (stress_frame == 90 || stress_frame == 270 || stress_frame == 450)) {
		float requested = stress_frame == 270 ? 90.0f : 120.0f;
		check_xr(app.xr.request_refresh(app.session, requested), "xrRequestDisplayRefreshRateFB");
		float current = 0;
		check_xr(app.xr.get_refresh(app.session, &current), "xrGetDisplayRefreshRateFB");
		if (fabsf(current - requested) > 0.5f) {
			fatal("physical refresh request did not apply");
		}
		fprintf(stderr, "psvr2-openxr-test: refresh cycle verified %.3f Hz frame=%llu\n", current,
		        (unsigned long long)stress_frame);
	}
	if (app.xr.request_refresh != nullptr && stress_frame == 30) {
		uint32_t count = 0;
		check_xr(app.xr.enumerate_refresh(app.session, 0, &count, nullptr), "xrEnumerateDisplayRefreshRatesFB");
		std::vector<float> rates(count);
		check_xr(app.xr.enumerate_refresh(app.session, count, &count, rates.data()),
		         "xrEnumerateDisplayRefreshRatesFB");
		fprintf(stderr, "psvr2-openxr-test: refresh rates count=%u\n", count);
		float previous = 0, after = 0;
		check_xr(app.xr.get_refresh(app.session, &previous), "xrGetDisplayRefreshRateFB");
		XrResult invalid = app.xr.request_refresh(app.session, 73.0f);
		if (invalid != XR_ERROR_DISPLAY_REFRESH_RATE_UNSUPPORTED_FB) {
			fatal("unsupported refresh request was not rejected");
		}
		check_xr(app.xr.get_refresh(app.session, &after), "xrGetDisplayRefreshRateFB");
		if (fabsf(previous - after) > 0.05f) {
			fatal("unsupported refresh request changed display mode");
		}
		fprintf(stderr, "psvr2-openxr-test: unsupported refresh rejected without mode change\n");
	}
}

static void
set_foveation_profile(application &app, int index)
{
	index = std::max(0, std::min(index, U_FOVEATION_PROFILE_COUNT - 1));
	if (index == app.foveation_profile_index) {
		return;
	}
	app.foveation_profile_index = index;
	++app.foveation_profile_revision;
	if (app.foveation_profile_revision == 0) {
		app.foveation_profile_revision = 1;
	}
	const struct u_foveation_profile *profile = u_foveation_profile_get(index);
	fprintf(stderr,
	        "psvr2-openxr-test: foveation profile -> %s (middle %.2f, peripheral %.2f); rebuilding rate maps\n",
	        profile->name, profile->middle_rate, profile->peripheral_rate);
}

static void
initialize_terminal_controls(application &app)
{
	if (!isatty(STDIN_FILENO)) {
		return;
	}
	app.terminal_input.old_flags = fcntl(STDIN_FILENO, F_GETFL, 0);
	if (app.terminal_input.old_flags < 0 || tcgetattr(STDIN_FILENO, &app.terminal_input.old_termios) != 0) {
		return;
	}
	struct termios raw = app.terminal_input.old_termios;
	raw.c_lflag &= ~(ICANON | ECHO);
	raw.c_cc[VMIN] = 0;
	raw.c_cc[VTIME] = 0;
	if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0 ||
	    fcntl(STDIN_FILENO, F_SETFL, app.terminal_input.old_flags | O_NONBLOCK) != 0) {
		tcsetattr(STDIN_FILENO, TCSANOW, &app.terminal_input.old_termios);
		return;
	}
	app.terminal_input.active = true;
	if (app.gaze_foveation) {
		fprintf(stderr,
		        "psvr2-openxr-test: live foveation controls: 1=reference 2=strong 3=aggressive "
		        "4=aggressive-plus 5=near-extreme 6=extreme, [ ]=step, r=reference\n");
	}
	if (!app.bit_depth_path.empty()) {
		fprintf(stderr, "psvr2-openxr-test: Return toggles, 8 or 1 selects 8-bit or 10-bit, q quits\n");
	}
	if (app.submit_depth_layer || app.target_fps > 0.0f) {
		fprintf(stderr, "psvr2-openxr-test: press f or Space to freeze/resume client updates%s, q quits\n",
		        app.test_generic_controller ? " (or controller primary button)" : "");
	}
	if (app.test_generic_controller) {
		fprintf(stderr, "psvr2-openxr-test: p cycles the input panel size (100%%, 50%%, 30%%, hidden)\n");
	}
}

static void
restore_terminal_controls(application &app)
{
	if (!app.terminal_input.active) {
		return;
	}
	tcsetattr(STDIN_FILENO, TCSANOW, &app.terminal_input.old_termios);
	fcntl(STDIN_FILENO, F_SETFL, app.terminal_input.old_flags);
	app.terminal_input.active = false;
}

static void
poll_terminal_controls(application &app)
{
	if (!app.terminal_input.active) {
		return;
	}
	char buffer[32];
	ssize_t count = 0;
	while ((count = read(STDIN_FILENO, buffer, sizeof(buffer))) > 0) {
		for (ssize_t i = 0; i < count; ++i) {
			const char key = buffer[i];
			if ((key == 'p' || key == 'P') && app.test_generic_controller) {
				const float sizes[] = {1.0f, 0.5f, 0.3f, 0.0f};
				size_t next = 0;
				for (size_t k = 0; k < 4; k++) {
					if (std::fabs(app.controller_panel_scale - sizes[k]) < 0.01f) {
						next = (k + 1) % 4;
					}
				}
				app.controller_panel_scale = sizes[next];
				fprintf(stderr, "psvr2-openxr-test: input panels %s\n",
				        sizes[next] == 0.0f   ? "hidden"
				        : sizes[next] == 1.0f ? "100%"
				        : sizes[next] == 0.5f ? "50%"
				                              : "30%");
				continue;
			}
			if (!app.bit_depth_path.empty()) {
				if (key == 'q') {
					app.exit_requested = true;
				} else if (key == '\n' || key == '\r' || key == ' ' || key == '8' || key == '1') {
					app.bit_depth_fine = key == '1' || (key != '8' && !app.bit_depth_fine);
					fprintf(stderr, "psvr2-openxr-test: showing the %s source\n",
					        app.bit_depth_fine ? "FP16 (10-bit)" : "8-bit");
				}
				continue;
			}
			if (key == 'f' || key == 'F' || key == ' ') {
				app.freeze_updates = !app.freeze_updates;
				fprintf(stderr, "psvr2-openxr-test: client updates %s\n",
				        app.freeze_updates ? "FROZEN (resubmitting last frame)" : "RESUMED");
				continue;
			}
			if (key == 'q' || key == 'Q') {
				app.exit_requested = true;
				continue;
			}
			if (!app.gaze_foveation) {
				continue;
			}
			if (key >= '1' && key <= '6') {
				set_foveation_profile(app, key - '1');
			} else if (key == ']' || key == '+') {
				set_foveation_profile(app, app.foveation_profile_index + 1);
			} else if (key == '[' || key == '-') {
				set_foveation_profile(app, app.foveation_profile_index - 1);
			} else if (key == 'r' || key == 'R') {
				set_foveation_profile(app, 0);
			}
		}
	}
}

static void
cleanup(application &app)
{
	restore_terminal_controls(app);
	app.renderer.shutdown();

	if (app.standard_foveation_profile != XR_NULL_HANDLE && app.xr.destroy_foveation_profile_fb != nullptr) {
		app.xr.destroy_foveation_profile_fb(app.standard_foveation_profile);
		app.standard_foveation_profile = XR_NULL_HANDLE;
	}
	if (app.fb_sparse_alt_profile != XR_NULL_HANDLE && app.xr.destroy_foveation_profile_fb != nullptr) {
		app.xr.destroy_foveation_profile_fb(app.fb_sparse_alt_profile);
		app.fb_sparse_alt_profile = XR_NULL_HANDLE;
	}
	for (view_swapchain &swapchain : app.swapchains) {
		// Standard Metal maps are borrowed from the runtime: never release.
		swapchain.standard_foveation_rate_map = nil;
		release_gaze_foveation_resources(swapchain);
		[swapchain.depth_texture release];
		swapchain.depth_texture = nil;
		if (swapchain.depth_handle != XR_NULL_HANDLE && app.xr.destroy_swapchain != nullptr) {
			app.xr.destroy_swapchain(swapchain.depth_handle);
			swapchain.depth_handle = XR_NULL_HANDLE;
		}
		if (swapchain.handle != XR_NULL_HANDLE && app.xr.destroy_swapchain != nullptr) {
			app.xr.destroy_swapchain(swapchain.handle);
			swapchain.handle = XR_NULL_HANDLE;
		}
	}
	if (app.gaze_space != XR_NULL_HANDLE && app.xr.destroy_space != nullptr) {
		app.xr.destroy_space(app.gaze_space);
		app.gaze_space = XR_NULL_HANDLE;
	}
	if (app.gaze_action != XR_NULL_HANDLE && app.xr.destroy_action != nullptr) {
		app.xr.destroy_action(app.gaze_action);
		app.gaze_action = XR_NULL_HANDLE;
	}
	if (app.gaze_action_set != XR_NULL_HANDLE && app.xr.destroy_action_set != nullptr) {
		app.xr.destroy_action_set(app.gaze_action_set);
		app.gaze_action_set = XR_NULL_HANDLE;
	}
	for (size_t hand = 0; hand < 2; ++hand) {
		if (app.controller_grip_spaces[hand] != XR_NULL_HANDLE) {
			app.xr.destroy_space(app.controller_grip_spaces[hand]);
			app.controller_grip_spaces[hand] = XR_NULL_HANDLE;
		}
		if (app.controller_aim_spaces[hand] != XR_NULL_HANDLE) {
			app.xr.destroy_space(app.controller_aim_spaces[hand]);
			app.controller_aim_spaces[hand] = XR_NULL_HANDLE;
		}
	}
	if (app.controller_action_set != XR_NULL_HANDLE && app.xr.destroy_action_set != nullptr) {
		app.xr.destroy_action_set(app.controller_action_set);
		app.controller_action_set = XR_NULL_HANDLE;
		app.controller_primary_action = XR_NULL_HANDLE;
		app.controller_secondary_action = XR_NULL_HANDLE;
		app.controller_trigger_action = XR_NULL_HANDLE;
		app.controller_squeeze_action = XR_NULL_HANDLE;
		app.controller_thumbstick_action = XR_NULL_HANDLE;
		app.controller_grip_action = XR_NULL_HANDLE;
		app.controller_grip_surface_action = XR_NULL_HANDLE;
		app.controller_aim_action = XR_NULL_HANDLE;
	}
	if (app.view_space != XR_NULL_HANDLE && app.xr.destroy_space != nullptr) {
		app.xr.destroy_space(app.view_space);
		app.view_space = XR_NULL_HANDLE;
	}
	if (app.app_space != XR_NULL_HANDLE && app.xr.destroy_space != nullptr) {
		app.xr.destroy_space(app.app_space);
		app.app_space = XR_NULL_HANDLE;
	}
	if (app.passthrough_layer != XR_NULL_HANDLE && app.xr.destroy_passthrough_layer != nullptr) {
		app.xr.destroy_passthrough_layer(app.passthrough_layer);
		app.passthrough_layer = XR_NULL_HANDLE;
	}
	if (app.passthrough != XR_NULL_HANDLE && app.xr.destroy_passthrough != nullptr) {
		app.xr.destroy_passthrough(app.passthrough);
		app.passthrough = XR_NULL_HANDLE;
	}
	if (app.session != XR_NULL_HANDLE && app.xr.destroy_session != nullptr) {
		app.xr.destroy_session(app.session);
		app.session = XR_NULL_HANDLE;
	}
	[app.command_queue release];
	app.command_queue = nil;
	if (app.instance != XR_NULL_HANDLE && app.xr.destroy_instance != nullptr) {
		app.xr.destroy_instance(app.instance);
		app.instance = XR_NULL_HANDLE;
	}
	if (app.loader.handle != nullptr) {
		dlclose(app.loader.handle);
		app.loader.handle = nullptr;
	}
}

static int
run(int argc, char **argv)
{
	const char *loader_path = nullptr;
	const char *survey_output = nullptr;
	const char *survey_hands = "both";
	XrEnvironmentBlendMode blend_mode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	bool submit_depth_layer = false;
	float target_fps = 0.0f;
	bool submit_passthrough = false;
	bool passthrough_only = false;
	bool test_gaze = false;
	bool test_generic_controller = false;
	float panel_scale = 1.0f;
	bool animate = false;
	bool gaze_calibrate = false;
	bool gaze_foveation = false;
	bool unity_rate_map = false;
	bool standard_foveation = false;
	bool standard_eye_foveation = false;
	bool fb_sparse_check = false;
	int foveation_profile_index = 0;
	std::string bit_depth_path;
	std::array<std::string, 2> lens_image_paths;
	uint32_t frame_limit = 0;
	eye_setup_mode eye_mode = eye_setup_mode::none;
	bool compensate_lens_gaze = false;
	for (int i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "--loader") == 0 && i + 1 < argc) {
			loader_path = argv[++i];
		} else if (strcmp(argv[i], "--blendmode") == 0) {
			if (i + 1 >= argc) {
				fatal("--blendmode requires Opaque or AlphaBlend");
			}
			const char *value = argv[++i];
			if (strcmp(value, "Opaque") == 0) {
				blend_mode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
			} else if (strcmp(value, "AlphaBlend") == 0) {
				blend_mode = XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND;
			} else {
				fatal("--blendmode requires Opaque or AlphaBlend");
			}
		} else if (strcmp(argv[i], "--depth-layer") == 0) {
			submit_depth_layer = true;
		} else if (strcmp(argv[i], "--target-fps") == 0) {
			char *end = nullptr;
			if (i + 1 >= argc || (target_fps = strtof(argv[++i], &end), *end != '\0') ||
			    !(target_fps >= 0.5f) || target_fps > 120.0f)
				fatal("--target-fps requires a rate from 0.5 to 120 Hz");
		} else if (strcmp(argv[i], "--passthrough") == 0) {
			submit_passthrough = true;
		} else if (strcmp(argv[i], "--passthrough-only") == 0) {
			submit_passthrough = true;
			passthrough_only = true;
		} else if (strcmp(argv[i], "--controller-survey-hand") == 0) {
			if (i + 1 >= argc)
				fatal("--controller-survey-hand requires both, left or right");
			survey_hands = argv[++i];
			if (strcmp(survey_hands, "both") && strcmp(survey_hands, "left") &&
			    strcmp(survey_hands, "right"))
				fatal("--controller-survey-hand requires both, left or right");
		} else if (strcmp(argv[i], "--controller-survey") == 0) {
			if (i + 1 >= argc || argv[i + 1][0] == '-')
				fatal("--controller-survey requires a new output directory");
			survey_output = argv[++i];
			test_generic_controller = true;
		} else if (strcmp(argv[i], "--generic-controller") == 0) {
			test_generic_controller = true;
		} else if (strcmp(argv[i], "--panel-scale") == 0) {
			char *end = nullptr;
			if (i + 1 >= argc || (panel_scale = strtof(argv[++i], &end), *end != '\0') ||
			    !(panel_scale >= 0) || panel_scale > 1)
				fatal("--panel-scale requires a size from 0 (hidden) to 1 (full)");
		} else if (strcmp(argv[i], "--lens-images") == 0) {
			if (i + 2 >= argc)
				fatal("--lens-images requires LEFT.png RIGHT.png");
			lens_image_paths = {argv[i + 1], argv[i + 2]};
			i += 2;
		} else if (strcmp(argv[i], "--bit-depth-image") == 0) {
			if (i + 1 >= argc)
				fatal("--bit-depth-image requires PHOTO.png");
			bit_depth_path = argv[++i];
		} else if (strcmp(argv[i], "--animate") == 0) {
			animate = true;
		} else if (strcmp(argv[i], "--eye-setup") == 0) {
			if (i + 1 >= argc || eye_mode != eye_setup_mode::none)
				fatal("--eye-setup requires one of ipd, ipd-live, calibrate, verify");
			const std::string mode = argv[++i];
			if (mode == "ipd" || mode == "ipd-live") {
				eye_mode = eye_setup_mode::lens;
				compensate_lens_gaze = mode == "ipd-live";
			} else if (mode == "calibrate")
				eye_mode = eye_setup_mode::calibrate;
			else if (mode == "verify")
				eye_mode = eye_setup_mode::verify;
			else
				fatal("--eye-setup requires one of ipd, ipd-live, calibrate, verify");
		} else if (strcmp(argv[i], "--gaze") == 0) {
			test_gaze = true;
		} else if (strcmp(argv[i], "--gaze-calibrate") == 0) {
			test_gaze = true;
			gaze_calibrate = true;
		} else if (strcmp(argv[i], "--gaze-foveation") == 0) {
			test_gaze = true;
			gaze_foveation = true;
		} else if (strcmp(argv[i], "--unity-rate-map") == 0) {
			unity_rate_map = true;
		} else if (strcmp(argv[i], "--frames") == 0) {
			char *end = nullptr;
			if (i + 1 >= argc)
				fatal("--frames requires a count from 1 to 1000000");
			const long count = strtol(argv[++i], &end, 10);
			if (*end != '\0' || count < 1 || count > 1000000)
				fatal("--frames requires a count from 1 to 1000000");
			frame_limit = (uint32_t)count;
		} else if (strcmp(argv[i], "--fb-foveation") == 0) {
			standard_foveation = true;
		} else if (strcmp(argv[i], "--fb-eye-foveation") == 0) {
			standard_foveation = true;
			standard_eye_foveation = true;
		} else if (strcmp(argv[i], "--fb-foveation-sparse-check") == 0) {
			fb_sparse_check = true;
		} else if (strcmp(argv[i], "--foveation-profile") == 0 && i + 1 < argc) {
			foveation_profile_index = u_foveation_profile_find(argv[++i]);
			if (foveation_profile_index < 0) {
				fprintf(stderr,
				        "Unknown foveation profile: %s (expected reference, strong, aggressive, "
				        "aggressive-plus, near-extreme, or extreme)\n",
				        argv[i]);
				return EXIT_FAILURE;
			}
		} else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			fprintf(
			    stderr,
			    "Usage: %s [--loader /path/to/libopenxr_loader.1.dylib] [--blendmode Opaque|AlphaBlend] "
			    "[--depth-layer] [--target-fps HZ] [--unity-rate-map] [--frames N] "
			    "[--passthrough|--passthrough-only] [--generic-controller [--panel-scale S]] "
			    "[--controller-survey "
			    "NEW-DIRECTORY] [--animate] "
			    "[--gaze|--gaze-calibrate|--gaze-foveation] "
			    "[--fb-foveation|--fb-eye-foveation] [--fb-foveation-sparse-check] "
			    "[--foveation-profile reference|strong|aggressive|aggressive-plus|near-extreme|extreme]\n"
			    "  --blendmode selects a supported environment blend mode (default Opaque). "
			    "AlphaBlend clears the background transparent and submits source alpha.\n"
			    "  --depth-layer submits the rendered Depth32Float attachment through "
			    "XR_KHR_composition_layer_depth.\n"
			    "  --target-fps HZ artificially throttles client submissions to HZ (0.5..120) "
			    "so the compositor reprojects reused frames.\n"
			    "  --passthrough submits XR_FB_passthrough behind the diagnostic scene.\n"
			    "  --passthrough-only submits only XR_FB_passthrough.\n"
			    "  --generic-controller validates XR_KHR_generic_controller on both hands and logs action "
			    "state, draws controller poses and head-relative input panels (green pressed, red "
			    "inactive).\n"
			    "  --panel-scale S sizes those panels from 0 (hidden) to 1 (full, default); smaller panels "
			    "sit "
			    "lower and further out. In a terminal, p cycles 100%%, 50%%, 30%% and hidden.\n"
			    "  --controller-survey NEW-DIRECTORY guides both hands through 28 placement/occlusion "
			    "trials, "
			    "records poses/events/summary; trigger starts, primary pauses, secondary skips. "
			    "Enable the service CTD recorder separately for camera/IMU evidence.\n"
			    "  --controller-survey-hand both|left|right selects hands (default both); add "
			    "--passthrough for cameras behind the survey.\n"
			    "  --animate adds orbiting boxes and a swinging white box, positioned for each frame's "
			    "predicted display time, to show repeated or mistimed frames.\n"
			    "  --gaze enables XR_EXT_eye_gaze_interaction and draws a yellow gaze marker.\n"
			    "  --eye-setup ipd|ipd-live|calibrate|verify opens guided PS VR2 eye setup and streams "
			    "JSON "
			    "status.\n"
			    "  --gaze-calibrate runs a 9-point head-relative calibration and saves it for the driver.\n"
			    "  --gaze-foveation renders through gaze-driven Metal VRR plus an application resolve "
			    "pass.\n"
			    "  --unity-rate-map binds a cached all-1.0 Metal rate map; no gaze or resolve pass.\n"
			    "  --frames N exits after N frame-loop iterations (default unlimited).\n"
			    "  --fb-foveation uses XR_FB_foveation with the Metal transport and compositor remap.\n"
			    "  --fb-eye-foveation adds XR_META_foveation_eye_tracked; gaze stays runtime-owned and "
			    "XR_EXT_eye_gaze_interaction is not enabled.\n"
			    "  --fb-foveation-sparse-check alternates rendered frames with frames that change the FB "
			    "state but re-submit the previous images unrendered.\n"
			    "  --foveation-profile selects the starting profile; FB maps reference/strong/aggressive+ "
			    "to LOW/MEDIUM/HIGH.\n"
			    "  While foveation is running in a terminal: 1-6 select profiles, [ and ] step, r restores "
			    "reference.\n"
			    "Environment: XR_RUNTIME_JSON selects the runtime; PSVR2_OPENXR_LOADER selects the loader. "
			    "PSVR2_CAMERA_STREAMS=1 enables the PS VR2 BC4 camera source; "
			    "PSVR2_GAZE_STREAMS=0 explicitly disables PS VR2 gaze capability.\n",
			    argv[0]);
			return EXIT_SUCCESS;
		} else {
			fprintf(stderr, "Unknown argument: %s\n", argv[i]);
			return EXIT_FAILURE;
		}
	}

	if (survey_output &&
	    (gaze_calibrate || test_gaze || standard_foveation || gaze_foveation || animate || passthrough_only)) {
		fatal(
		    "controller survey requires its dedicated scene; gaze, animation, foveation and passthrough-only "
		    "modes cannot be combined");
	}
	if (!survey_output && strcmp(survey_hands, "both"))
		fatal("--controller-survey-hand requires --controller-survey");
	if (eye_mode != eye_setup_mode::none &&
	    (survey_output || test_generic_controller || test_gaze || animate || submit_passthrough ||
	     submit_depth_layer || standard_foveation || unity_rate_map || !lens_image_paths[0].empty() ||
	     !bit_depth_path.empty() || frame_limit)) {
		fatal("--eye-setup is a dedicated headset scene");
	}
	application app;
	app.eye_setup.mode = eye_mode;
	app.eye_setup.compensate_lens_gaze = compensate_lens_gaze;
	if (survey_output)
		app.controller_survey.open(survey_output, survey_hands, submit_passthrough);
	app.blend_mode = blend_mode;
	app.submit_depth_layer = submit_depth_layer;
	app.target_fps = target_fps;
	if (target_fps > 0.0f) {
		fprintf(stderr, "psvr2-openxr-test: throttling client submissions to %.2f Hz\n", target_fps);
	}
	app.submit_passthrough = submit_passthrough;
	app.passthrough_only = passthrough_only;
	if (unity_rate_map && (gaze_foveation || standard_foveation || passthrough_only || survey_output)) {
		fatal("--unity-rate-map requires the ordinary scene without other foveation modes");
	}
	if (gaze_foveation && standard_foveation) {
		fatal("legacy gaze-foveation modes cannot be combined with --fb-foveation/--fb-eye-foveation");
	}
	if (standard_foveation && submit_depth_layer) {
		fatal("standard FB foveation cannot yet be combined with --depth-layer");
	}
	if (fb_sparse_check && !standard_foveation) {
		fatal("--fb-foveation-sparse-check requires --fb-foveation or --fb-eye-foveation");
	}
	if (gaze_foveation && submit_depth_layer) {
		fatal("--gaze-foveation cannot currently be combined with --depth-layer");
	}
	if (!lens_image_paths[0].empty() && (submit_depth_layer || survey_output || standard_foveation ||
	                                     gaze_foveation || unity_rate_map || passthrough_only))
		fatal(
		    "--lens-images cannot be combined with depth, survey, foveation, rate-map or passthrough-only "
		    "modes");
	app.bit_depth_path = bit_depth_path;
	if (!app.bit_depth_path.empty() &&
	    (!lens_image_paths[0].empty() || submit_depth_layer || survey_output || standard_foveation ||
	     gaze_foveation || unity_rate_map || passthrough_only || test_generic_controller))
		fatal("--bit-depth-image cannot be combined with other scene modes");
	app.lens_image_paths = lens_image_paths;
	app.test_gaze = test_gaze || compensate_lens_gaze || eye_mode == eye_setup_mode::calibrate ||
	                eye_mode == eye_setup_mode::verify;
	app.test_generic_controller = test_generic_controller;
	app.controller_panel_scale = panel_scale;
	app.animate = animate;
	if (animate) {
		fprintf(stderr, "psvr2-openxr-test: animated objects enabled\n");
	}
	app.gaze_calibrate = gaze_calibrate;
	app.gaze_foveation = gaze_foveation;
	app.unity_rate_map = unity_rate_map;
	app.standard_foveation = standard_foveation;
	app.standard_eye_foveation = standard_eye_foveation;
	app.fb_sparse_check = fb_sparse_check;
	app.foveation_profile_index = foveation_profile_index;
	if (gaze_foveation || standard_foveation) {
		const struct u_foveation_profile *profile = u_foveation_profile_get(foveation_profile_index);
		fprintf(stderr, "psvr2-openxr-test: starting foveation profile %s (middle %.2f, peripheral %.2f)%s\n",
		        profile->name, profile->middle_rate, profile->peripheral_rate,
		        standard_eye_foveation ? " with runtime-owned META gaze"
		        : standard_foveation   ? " through standard FB policy"
		                               : "");
	}
	app.loader = open_openxr_loader(loader_path);
	fprintf(stderr, "psvr2-openxr-test: OpenXR loader %s\n", app.loader.path.c_str());
	load_global_xr_functions(app.loader, app.xr);
	create_instance(app);
	create_system_and_session(app);
	create_gaze_resources(app);
	create_generic_controller_resources(app);
	if (eye_mode != eye_setup_mode::none) {
		create_eye_setup_controls(app);
	}
	attach_action_sets(app);
	create_passthrough_resources(app);
	create_swapchains(app);
	if (!app.lens_image_paths[0].empty())
		load_lens_textures(app);
	create_standard_foveation_resources(app);
	initialize_terminal_controls(app);

	uint32_t frame_count = 0;
	const auto startup_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	int64_t next_frame_ns = 0;
	const int64_t target_period_ns =
	    app.target_fps > 0.0f ? (int64_t)(1000000000.0 / (double)app.target_fps) : 0;
	while (!g_stop_requested && !app.exit_requested) {
		if (!poll_events(app)) {
			break;
		}
		poll_terminal_controls(app);
		if (eye_mode != eye_setup_mode::none && app.eye_setup.first_frame == 0 &&
		    std::chrono::steady_clock::now() >= startup_deadline) {
			fatal("Timed out waiting for the PS VR2 view. Put on the headset and close other XR apps.");
		}
		if (!app.session_running) {
			usleep(10000);
			next_frame_ns = 0;
			continue;
		}
		if (target_period_ns > 0 && !app.freeze_updates) {
			struct timespec ts = {};
			clock_gettime(CLOCK_UPTIME_RAW, &ts);
			int64_t now_ns = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
			if (next_frame_ns == 0) {
				next_frame_ns = now_ns + target_period_ns;
			} else if (now_ns < next_frame_ns) {
				int64_t rem_us = (next_frame_ns - now_ns) / 1000;
				usleep((useconds_t)(rem_us > 5000 ? 5000 : rem_us));
				continue;
			} else {
				next_frame_ns += target_period_ns;
				if (next_frame_ns <= now_ns) {
					next_frame_ns = now_ns + target_period_ns;
				}
			}
		}
		poll_generic_controller(app);
		render_frame(app);
		if (frame_limit != 0 && ++frame_count >= frame_limit) {
			break;
		}
	}

	if (survey_output) {
		struct timespec now
		{
		};
		clock_gettime(CLOCK_UPTIME_RAW, &now);
		app.controller_survey.event(now.tv_sec * int64_t{1000000000} + now.tv_nsec, 0, "closed");
		if (!app.controller_survey.close())
			throw std::runtime_error("controller survey output write failed");
	}
	app.eye_setup.fit_monitor.stop();
	cleanup(app);
	if (eye_mode != eye_setup_mode::none) {
		if (app.eye_setup.saved || app.eye_setup.done) {
			report_eye_setup(app, app.eye_setup.saved ? "saved" : "done");
		} else if (app.eye_setup.cancelled || g_stop_requested || app.exit_requested) {
			report_eye_setup(app, "cancelled");
			return 130;
		} else {
			fprintf(stderr, "The OpenXR session ended before eye setup finished.\n");
			return EXIT_FAILURE;
		}
	}
	return EXIT_SUCCESS;
}

int
main(int argc, char **argv)
{
	signal(SIGINT, handle_signal);
	signal(SIGTERM, handle_signal);
	@autoreleasepool {
		try {
			return run(argc, argv);
		} catch (const std::exception &error) {
			fprintf(stderr, "psvr2-openxr-test: %s\n", error.what());
			return EXIT_FAILURE;
		}
	}
}
