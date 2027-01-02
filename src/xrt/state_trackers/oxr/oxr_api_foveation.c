// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief XR_FB_swapchain_update_state and XR_FB_foveation entrypoints.
 */

#include "oxr_api_funcs.h"
#include "oxr_api_verify.h"
#include "oxr_foveation_policy.h"
#include "oxr_handle_base.h"
#include "oxr_logger.h"
#include "oxr_objects.h"
#include "oxr_roles.h"

#include "util/u_trace_marker.h"
#include "math/m_api.h"
#include "os/os_time.h"
#include "util/u_time.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef OXR_HAVE_MNDX_foveation_metal
#include "metal/m_metal_foveation_angular.h"
#endif


#if defined(OXR_HAVE_FB_foveation) || defined(OXR_HAVE_META_foveation_eye_tracked)
static bool
get_current_view_fovs(struct oxr_session *sess, struct xrt_fov out_fovs[XRT_MAX_VIEWS], uint32_t *out_view_count)
{
	if (sess == NULL || out_fovs == NULL || out_view_count == NULL) {
		return false;
	}

	struct xrt_device *head = GET_STATIC_XDEV_BY_ROLE(sess->sys, head);
	if (head == NULL || head->hmd == NULL || head->hmd->view_count == 0) {
		return false;
	}

	uint32_t view_count = (uint32_t)head->hmd->view_count;
	if (view_count > XRT_MAX_VIEWS) {
		view_count = XRT_MAX_VIEWS;
	}

	const struct xrt_vec3 default_eye_relation = {
	    sess->ipd_meters,
	    0.0f,
	    0.0f,
	};
	struct xrt_space_relation head_relation = XRT_SPACE_RELATION_ZERO;
	struct xrt_pose poses[XRT_MAX_VIEWS] = {0};
	const enum xrt_view_type view_type = view_count == 1 ? XRT_VIEW_TYPE_MONO : XRT_VIEW_TYPE_STEREO;

	xrt_result_t xret = xrt_device_get_view_poses(head, &default_eye_relation, os_monotonic_get_ns(), view_type,
	                                              view_count, &head_relation, out_fovs, poses);
	if (xret != XRT_SUCCESS) {
		return false;
	}

	*out_view_count = view_count;
	return true;
}
#endif


#ifdef OXR_HAVE_META_foveation_eye_tracked
static XrResult
eye_tracking_acquire(struct oxr_logger *log, struct oxr_session *sess)
{
	struct xrt_device *eyes = GET_STATIC_XDEV_BY_ROLE(sess->sys, eyes);
	if (eyes == NULL || !eyes->supported.eye_gaze || sess->sys->xso->semantic.view == NULL) {
		return oxr_error(log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "Eye-tracked foveation requires an internal eye-gaze device and view space");
	}

	if (sess->eye_tracked_foveation.active_swapchain_count == 0) {
		xrt_result_t xret = xrt_system_devices_feature_inc(sess->sys->xsysd, XRT_DEVICE_FEATURE_EYE_TRACKING);
		if (xret != XRT_SUCCESS) {
			return oxr_error(log, XR_ERROR_FEATURE_UNSUPPORTED,
			                 "Could not enable runtime-owned eye tracking (%d)", (int)xret);
		}
		sess->eye_tracked_foveation.feature_acquired = true;

		xret = xrt_space_overseer_create_pose_space(sess->sys->xso, eyes, XRT_INPUT_GENERIC_EYE_GAZE_POSE,
		                                            &sess->eye_tracked_foveation.gaze_space);
		if (xret != XRT_SUCCESS || sess->eye_tracked_foveation.gaze_space == NULL) {
			(void)xrt_system_devices_feature_dec(sess->sys->xsysd, XRT_DEVICE_FEATURE_EYE_TRACKING);
			sess->eye_tracked_foveation.feature_acquired = false;
			return oxr_error(log, XR_ERROR_FEATURE_UNSUPPORTED,
			                 "Could not create runtime-private eye-gaze space (%d)", (int)xret);
		}
	}

	sess->eye_tracked_foveation.active_swapchain_count++;
	return XR_SUCCESS;
}

static void
eye_tracking_release(struct oxr_session *sess)
{
	if (sess == NULL || sess->eye_tracked_foveation.active_swapchain_count == 0) {
		return;
	}

	sess->eye_tracked_foveation.active_swapchain_count--;
	if (sess->eye_tracked_foveation.active_swapchain_count != 0) {
		return;
	}

	xrt_space_reference(&sess->eye_tracked_foveation.gaze_space, NULL);
	if (sess->eye_tracked_foveation.feature_acquired) {
		(void)xrt_system_devices_feature_dec(sess->sys->xsysd, XRT_DEVICE_FEATURE_EYE_TRACKING);
		sess->eye_tracked_foveation.feature_acquired = false;
	}
	sess->eye_tracked_foveation.valid = false;
}

static bool
sample_eye_tracked_centres(struct oxr_session *sess,
                           const struct xrt_fov *fovs,
                           uint32_t view_count,
                           struct xrt_foveation_state *state)
{
	if (sess == NULL || state == NULL || fovs == NULL || view_count == 0 ||
	    sess->eye_tracked_foveation.gaze_space == NULL || sess->sys->xso->semantic.view == NULL) {
		return false;
	}

	const struct xrt_pose identity = XRT_POSE_IDENTITY;
	struct xrt_space_relation relation = XRT_SPACE_RELATION_ZERO;
	xrt_result_t xret = xrt_space_overseer_locate_space(
	    sess->sys->xso, sess->sys->xso->semantic.view, &identity, os_monotonic_get_ns(),
	    sess->eye_tracked_foveation.gaze_space, &identity, &relation);
	if (xret != XRT_SUCCESS) {
		return false;
	}

	const enum xrt_space_relation_flags required = (enum xrt_space_relation_flags)(
	    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT);
	if ((relation.relation_flags & required) != required) {
		return false;
	}

	const struct xrt_vec3 forward = {0.0f, 0.0f, -1.0f};
	struct xrt_vec3 direction = {0};
	math_quat_rotate_vec3(&relation.pose.orientation, &forward, &direction);

	return oxr_foveation_resolve_gaze_centres(&direction, fovs, view_count, state->vertical_offset_degrees, state);
}

static void
store_eye_tracked_state(struct oxr_session *sess, const struct xrt_foveation_state *state, bool gaze_valid)
{
	for (uint32_t i = 0; i < XR_FOVEATION_CENTER_SIZE_META; ++i) {
		if (i < state->view_count && state->views[i].center_valid) {
			sess->eye_tracked_foveation.center[i].x = state->views[i].center.x;
			sess->eye_tracked_foveation.center[i].y = state->views[i].center.y;
		} else {
			sess->eye_tracked_foveation.center[i] = (XrVector2f){0.0f, 0.0f};
		}
	}
	sess->eye_tracked_foveation.valid = gaze_valid;
	sess->eye_tracked_foveation.revision++;
}
#endif // OXR_HAVE_META_foveation_eye_tracked


#ifdef OXR_HAVE_FB_foveation
static XrResult
oxr_foveation_profile_destroy(struct oxr_logger *log, struct oxr_handle_base *hb)
{
	(void)log;
	struct oxr_foveation_profile *profile = (struct oxr_foveation_profile *)hb;
	XrFoveationProfileFB xr_profile = oxr_foveation_profile_to_openxr(profile);

	/*
	 * Swapchains retain a copy of the effective policy, never a dependency on
	 * this object. Clear only the informational source handle so
	 * xrGetSwapchainStateFB never returns a handle that has been destroyed.
	 */
	if (profile->sess != NULL) {
		for (uint32_t i = 0; i < profile->sess->handle.children.count; ++i) {
			struct oxr_handle_base *child = profile->sess->handle.children.handles[i];
			if (child == NULL || child->debug != OXR_XR_DEBUG_SWAPCHAIN) {
				continue;
			}

			struct oxr_swapchain *sc = (struct oxr_swapchain *)child;
			if (sc->foveation_source_profile == xr_profile) {
				sc->foveation_source_profile = XR_NULL_HANDLE;
			}
		}
	}

#ifdef OXR_HAVE_MNDX_foveation_metal
	m_metal_foveation_angular_destroy(profile->angular);
#ifdef OXR_HAVE_META_foveation_eye_tracked
	if (profile->angular_eye_acquired)
		eye_tracking_release(profile->sess);
#endif
#endif
	free(profile);
	return XR_SUCCESS;
}

static XrResult
foveation_parse_error(struct oxr_logger *log, enum oxr_foveation_parse_result result)
{
	switch (result) {
	case OXR_FOVEATION_PARSE_SUCCESS: return XR_SUCCESS;
	case OXR_FOVEATION_PARSE_INVALID_LEVEL:
		return oxr_error(log, XR_ERROR_VALIDATION_FAILURE, "Invalid XrFoveationLevelFB");
	case OXR_FOVEATION_PARSE_INVALID_DYNAMIC:
		return oxr_error(log, XR_ERROR_VALIDATION_FAILURE, "Invalid XrFoveationDynamicFB");
	case OXR_FOVEATION_PARSE_UNSUPPORTED_CONFIGURATION:
		return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
		                 "Foveation profile chain requires XR_FB_foveation_configuration");
	case OXR_FOVEATION_PARSE_UNSUPPORTED_EYE_TRACKED:
		return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
		                 "Eye-tracked profile requires XR_META_foveation_eye_tracked");
	case OXR_FOVEATION_PARSE_INVALID_EYE_TRACKED_FLAGS:
		return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
		                 "XrFoveationEyeTrackedProfileCreateInfoMETA::flags must be zero");
	default: return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Unknown foveation parse result");
	}
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrCreateFoveationProfileFB(XrSession session,
                               const XrFoveationProfileCreateInfoFB *createInfo,
                               XrFoveationProfileFB *profile)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrCreateFoveationProfileFB");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, createInfo, XR_TYPE_FOVEATION_PROFILE_CREATE_INFO_FB);
	OXR_VERIFY_ARG_NOT_NULL(&log, profile);

	struct oxr_instance *inst = sess->sys->inst;
#ifdef OXR_HAVE_MNDX_foveation_metal
	const XrBaseInStructure *chain = createInfo->next;
	for (const XrBaseInStructure *p = chain; p; p = p->next) {
		if (p->type == XR_TYPE_FOVEATION_METAL_ANGULAR_SHAPE_CREATE_INFO_MNDX &&
		    (chain->type != XR_TYPE_FOVEATION_METAL_ANGULAR_PROFILE_CREATE_INFO_MNDX || p != chain->next))
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Shape requires an angular profile");
		if (p->type == XR_TYPE_FOVEATION_METAL_ANGULAR_PROFILE_CREATE_INFO_MNDX && p != chain)
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "Angular profile must be the sole policy chain");
	}
	if (chain && chain->type == XR_TYPE_FOVEATION_METAL_ANGULAR_PROFILE_CREATE_INFO_MNDX) {
		const XrFoveationMetalAngularProfileCreateInfoMNDX *a = (const void *)chain;
		if (!inst->extensions.MNDX_foveation_metal || a->eyeTracked > XR_TRUE) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "Invalid angular profile chain or extension not enabled");
		}
		if (!sess->sys->suggested_metal_device || !sess->compositor ||
		    sess->gfx_ext != OXR_SESSION_GRAPHICS_EXT_METAL) {
			return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED, "Angular maps require a Metal session");
		}
		if (a->eyeTracked) {
#ifdef OXR_HAVE_META_foveation_eye_tracked
			if (!inst->extensions.META_foveation_eye_tracked)
#endif
				return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
				                 "Angular gaze requires META_foveation_eye_tracked");
		}
		struct u_foveation_angular_config config = {
		    .outer = a->peripheralRate,
		    .core = a->coreAngleDegrees,
		    .edge = a->transitionAngleDegrees,
		    .step = a->gazeStepDegrees,
		    .eye_tracked = a->eyeTracked != XR_FALSE,
		    .shape = U_FOVEATION_ANGULAR_SMOOTHSTEP,
		};
		if (a->next) {
			const XrFoveationMetalAngularShapeCreateInfoMNDX *shape = a->next;
			if (shape->type != XR_TYPE_FOVEATION_METAL_ANGULAR_SHAPE_CREATE_INFO_MNDX || shape->next)
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Invalid angular shape chain");
			config.shape = (enum u_foveation_angular_shape)shape->shape;
			config.sigma_degrees = shape->sigmaDegrees;
		}
		if (!u_foveation_angular_config_valid(&config))
			return XR_ERROR_VALIDATION_FAILURE;
		struct oxr_foveation_profile *fp = NULL;
		OXR_ALLOCATE_HANDLE_OR_RETURN(&log, fp, OXR_XR_DEBUG_FOVEATION_PROFILE, oxr_foveation_profile_destroy,
		                              &sess->handle);
		fp->sess = sess;
		fp->angular = m_metal_foveation_angular_create(sess->sys->suggested_metal_device, &config);
		if (!fp->angular) {
			oxr_handle_destroy(&log, &fp->handle);
			return XR_ERROR_FEATURE_UNSUPPORTED;
		}
		fp->angular_config = config;
		fp->angular_eye_tracked = config.eye_tracked;
		*profile = oxr_foveation_profile_to_openxr(fp);
		return oxr_session_success_result(sess);
	}
#endif

	struct u_foveation_request request = {0};
	enum oxr_foveation_parse_result parsed =
	    oxr_foveation_request_from_fb(createInfo,
#ifdef OXR_HAVE_FB_foveation_configuration
	                                  inst->extensions.FB_foveation_configuration,
#else
	                                  false,
#endif
#ifdef OXR_HAVE_META_foveation_eye_tracked
	                                  inst->extensions.META_foveation_eye_tracked,
#else
	                                  false,
#endif
	                                  &request);
	if (parsed != OXR_FOVEATION_PARSE_SUCCESS) {
		return foveation_parse_error(&log, parsed);
	}

	struct oxr_foveation_profile *fp = NULL;
	OXR_ALLOCATE_HANDLE_OR_RETURN(&log, fp, OXR_XR_DEBUG_FOVEATION_PROFILE, oxr_foveation_profile_destroy,
	                              &sess->handle);
	fp->sess = sess;
	fp->request = request;

	*profile = oxr_foveation_profile_to_openxr(fp);
	return oxr_session_success_result(sess);
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrDestroyFoveationProfileFB(XrFoveationProfileFB profile)
{
	OXR_TRACE_MARKER();

	struct oxr_foveation_profile *fp;
	struct oxr_logger log;
	OXR_VERIFY_FOVEATION_PROFILE_AND_INIT_LOG(&log, profile, fp, "xrDestroyFoveationProfileFB");

	return oxr_handle_destroy(&log, &fp->handle);
}
#endif // OXR_HAVE_FB_foveation


#ifdef OXR_HAVE_FB_swapchain_update_state
#ifdef OXR_HAVE_MNDX_foveation_metal
/*
 * The gaze for an angular map: yaw and pitch through the reference view of
 * @p target. Acquires the runtime-private eye tracker on first use.
 */
static bool
angular_gaze(struct oxr_logger *log,
             struct oxr_session *sess,
             bool eye_tracked,
             bool *eye_acquired,
             const struct u_foveation_angular_target *target,
             uint32_t reference_view,
             float *out_yaw,
             float *out_pitch)
{
	bool valid = false;
#ifdef OXR_HAVE_META_foveation_eye_tracked
	if (eye_tracked) {
		struct xrt_device *eyes = GET_STATIC_XDEV_BY_ROLE(sess->sys, eyes);
		if (!*eye_acquired && eyes && eyes->supported.eye_gaze &&
		    XR_SUCCEEDED(eye_tracking_acquire(log, sess))) {
			*eye_acquired = true;
		}
		struct xrt_fov fovs[XRT_MAX_VIEWS] = {0};
		uint32_t count = 0;
		struct xrt_foveation_state gaze = {0};
		if (*eye_acquired && get_current_view_fovs(sess, fovs, &count) && reference_view < count) {
			valid = sample_eye_tracked_centres(sess, fovs, count, &gaze);
			if (valid) {
				const struct xrt_vec2 *center = &gaze.views[reference_view].center;
				u_foveation_angular_angles(&target->views[0], center->x, center->y, out_yaw, out_pitch);
			}
		}
	}
#else
	(void)log;
	(void)sess;
	(void)eye_tracked;
	(void)eye_acquired;
	(void)target;
	(void)reference_view;
	(void)out_yaw;
	(void)out_pitch;
#endif
	return valid;
}

static void
image_maps_unbind_all(struct oxr_swapchain *sc)
{
	if (sc->swapchain == NULL || sc->sess->gfx_ext != OXR_SESSION_GRAPHICS_EXT_METAL) {
		return;
	}
	struct xrt_swapchain_metal *xscm = xrt_swapchain_metal(sc->swapchain);
	for (uint32_t i = 0; i < sc->swapchain->image_count; i++) {
		(void)u_foveation_angular_bind_metal_texture(xscm->images[i], NULL);
	}
}

void
oxr_swapchain_image_maps_clear(struct oxr_swapchain *sc)
{
	if (sc->image_maps.provider == NULL) {
		return;
	}
	image_maps_unbind_all(sc);
	m_metal_foveation_angular_destroy(sc->image_maps.provider);
	os_mutex_destroy(&sc->image_maps.lock);
#ifdef OXR_HAVE_META_foveation_eye_tracked
	if (sc->image_maps.eye_acquired) {
		eye_tracking_release(sc->sess);
	}
#endif
	memset(&sc->image_maps, 0, sizeof(sc->image_maps));
}

static XrResult
image_maps_start(struct oxr_logger *log, struct oxr_swapchain *sc, struct oxr_foveation_profile *fp)
{
	if (sc->sess->gfx_ext != OXR_SESSION_GRAPHICS_EXT_METAL || sc->swapchain == NULL) {
		return oxr_error(log, XR_ERROR_FEATURE_UNSUPPORTED, "Image rate maps need a Metal swapchain");
	}
	if (!u_foveation_angular_bind_metal_texture(xrt_swapchain_metal(sc->swapchain)->images[0], NULL)) {
		return oxr_error(log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "Image rate maps need threshold-foveation's Metal bindings");
	}
	struct m_metal_foveation_angular *provider =
	    m_metal_foveation_angular_create(sc->sess->sys->suggested_metal_device, &fp->angular_config);
	if (provider == NULL) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Could not create the image rate map provider");
	}
	// The views last submitted stay valid when only the profile changes.
	if (sc->image_maps.provider != NULL) {
		os_mutex_lock(&sc->image_maps.lock);
	}
	struct u_foveation_angular_target target = sc->image_maps.target, stereo = sc->image_maps.stereo;
	bool have_target = sc->image_maps.have_target, have_stereo = sc->image_maps.have_stereo;
	uint32_t reference_view = sc->image_maps.reference_view, view_count = sc->image_maps.view_count;
	if (sc->image_maps.provider != NULL) {
		os_mutex_unlock(&sc->image_maps.lock);
	}
	oxr_swapchain_image_maps_clear(sc);
	if (os_mutex_init(&sc->image_maps.lock) != 0) {
		m_metal_foveation_angular_destroy(provider);
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Could not create the image rate map lock");
	}
	sc->image_maps.provider = provider;
	sc->image_maps.config = fp->angular_config;
	sc->image_maps.eye_tracked = fp->angular_config.eye_tracked;
	sc->image_maps.target = target;
	sc->image_maps.have_target = have_target;
	sc->image_maps.reference_view = reference_view;
	sc->image_maps.view_count = view_count;
	sc->image_maps.stereo = stereo;
	sc->image_maps.have_stereo = have_stereo;
	return XR_SUCCESS;
}

void
oxr_swapchain_image_maps_note_views(struct oxr_swapchain *sc,
                                    const XrCompositionLayerProjectionView *views,
                                    uint32_t view_count)
{
	if (sc->image_maps.provider == NULL || view_count == 0) {
		return;
	}
	struct u_foveation_angular_target target = {.width = sc->width, .height = sc->height};
	uint32_t found = 0, reference = 0;
	for (uint32_t i = 0; i < view_count && found < 2; i++) {
		if (views[i].subImage.swapchain != oxr_swapchain_to_openxr(sc)) {
			continue;
		}
		const XrRect2Di *r = &views[i].subImage.imageRect;
		const XrFovf *f = &views[i].fov;
		target.views[found] =
		    (struct u_foveation_angular_view){r->offset.x,  r->offset.y,   r->extent.width, r->extent.height,
		                                      f->angleLeft, f->angleRight, f->angleUp,      f->angleDown};
		if (found++ == 0) {
			reference = i;
		}
	}
	if (found == 0) {
		return;
	}
	// One eye per swapchain: the map covers that eye alone.
	if (found == 1) {
		target.views[1] = target.views[0];
	}
	if (!u_foveation_angular_target_valid(&target)) {
		return;
	}
	/* Both eyes, each in its own swapchain's coordinates, for the process's profile: a
	 * driver that reads it foveates both eyes, which an image of a one-eye swapchain
	 * cannot describe. */
	struct u_foveation_angular_target stereo = {0};
	bool have_stereo = false;
	if (view_count >= 2) {
		for (uint32_t i = 0; i < 2; i++) {
			const XrRect2Di *r = &views[i].subImage.imageRect;
			const XrFovf *f = &views[i].fov;
			stereo.views[i] = (struct u_foveation_angular_view){
			    r->offset.x,  r->offset.y,   r->extent.width, r->extent.height,
			    f->angleLeft, f->angleRight, f->angleUp,      f->angleDown};
			if (r->offset.x >= 0 && r->extent.width > 0 && r->offset.y >= 0 && r->extent.height > 0) {
				const uint32_t right = (uint32_t)(r->offset.x + r->extent.width);
				const uint32_t bottom = (uint32_t)(r->offset.y + r->extent.height);
				stereo.width = right > stereo.width ? right : stereo.width;
				stereo.height = bottom > stereo.height ? bottom : stereo.height;
			}
		}
		have_stereo = u_foveation_angular_target_valid(&stereo);
	}
	os_mutex_lock(&sc->image_maps.lock);
	sc->image_maps.target = target;
	sc->image_maps.reference_view = reference;
	sc->image_maps.view_count = found;
	sc->image_maps.have_target = true;
	sc->image_maps.stereo = stereo;
	sc->image_maps.have_stereo = have_stereo;
	os_mutex_unlock(&sc->image_maps.lock);
}

/*
 * Every five seconds while maps are made: how many acquires had a valid gaze sample,
 * the range of the sampled centre, and how many maps were built off centre. Shows
 * whether the maps follow the eyes, which nothing else logs.
 */
static void
image_maps_log_gaze(struct oxr_logger *log,
                    struct oxr_swapchain *sc,
                    bool valid,
                    float yaw,
                    float pitch,
                    const struct u_foveation_angular_history *history)
{
	__typeof__(sc->image_maps.gaze_log) *g = &sc->image_maps.gaze_log;
	const int64_t now = os_monotonic_get_ns();
	if (g->since_ns == 0) {
		g->since_ns = now;
	}
	if (valid) {
		if (g->valid++ == 0) {
			g->yaw_min = g->yaw_max = yaw;
			g->pitch_min = g->pitch_max = pitch;
		}
		g->yaw_min = fminf(g->yaw_min, yaw);
		g->yaw_max = fmaxf(g->yaw_max, yaw);
		g->pitch_min = fminf(g->pitch_min, pitch);
		g->pitch_max = fmaxf(g->pitch_max, pitch);
	} else {
		g->invalid++;
	}
	if (history->have_gaze && (history->yaw != 0.f || history->pitch != 0.f)) {
		g->off_centre++;
	}
	if (now - g->since_ns < 5 * U_TIME_1S_IN_NS) {
		return;
	}
	if (g->valid > 0) {
		oxr_log(log,
		        "Image maps gaze (%ux%u): %u of %u acquires had gaze, yaw %.1f..%.1f pitch %.1f..%.1f deg, "
		        "%u maps off centre",
		        sc->width, sc->height, g->valid, g->valid + g->invalid, g->yaw_min, g->yaw_max, g->pitch_min,
		        g->pitch_max, g->off_centre);
	} else {
		oxr_log(log, "Image maps gaze (%ux%u): no gaze in %u acquires (eye tracking %s, eye device %s)",
		        sc->width, sc->height, g->invalid, sc->image_maps.eye_tracked ? "requested" : "not requested",
		        sc->image_maps.eye_acquired ? "acquired" : "not acquired");
	}
	*g = (__typeof__(*g)){.since_ns = now};
}

void
oxr_swapchain_image_maps_bind(struct oxr_logger *log, struct oxr_swapchain *sc, uint32_t index)
{
	if (sc->image_maps.provider == NULL) {
		return;
	}
	void *texture = xrt_swapchain_metal(sc->swapchain)->images[index];
	void *map = NULL;
	struct u_foveation_angular_history history = {0};
	os_mutex_lock(&sc->image_maps.lock);
	const struct u_foveation_angular_target target = sc->image_maps.target, stereo = sc->image_maps.stereo;
	const bool have_target = sc->image_maps.have_target, have_stereo = sc->image_maps.have_stereo;
	const uint32_t reference_view = sc->image_maps.reference_view, view_count = sc->image_maps.view_count;
	os_mutex_unlock(&sc->image_maps.lock);
	if (have_target) {
		float yaw = 0, pitch = 0;
		bool valid = angular_gaze(log, sc->sess, sc->image_maps.eye_tracked, &sc->image_maps.eye_acquired,
		                          &target, reference_view, &yaw, &pitch);
		struct m_metal_foveation_angular_result result = {0};
		if (m_metal_foveation_angular_lookup(sc->image_maps.provider, &target, valid, yaw, pitch, false,
		                                     &result)) {
			map = result.map;
			history = result.history;
		} else if (!sc->image_maps.warned) {
			sc->image_maps.warned = true;
			oxr_warn(log, "Image rate map lookup failed; images are published without a map");
		}
		image_maps_log_gaze(log, sc, valid, yaw, pitch, &history);
	}
	// Until the first projection layer names its views, the image carries no map.
	if (map == NULL) {
		(void)u_foveation_angular_bind_metal_texture(texture, NULL);
		if (!(sc->image_maps.reported & 1)) {
			sc->image_maps.reported |= 1;
			oxr_log(log, "Image maps: swapchain %ux%u has no map yet (views known: %s)", sc->width,
			        sc->height, have_target ? "yes" : "no");
		}
		return;
	}
	/* A one-layer map cannot bind on an array image (one eye per layer), but the profile
	 * still serves a driver that builds its own maps for the application's targets. */
	const bool bound = u_foveation_angular_bind_metal_texture(texture, map);
	// The profile behind the map, per view, for a driver foveating the application's
	// own targets; the revision marks a new frame.
	const uint64_t revision = os_monotonic_get_ns();
	const bool published = u_foveation_angular_publish_profile(&sc->image_maps.config, &target, view_count,
	                                                           &history, revision, texture);
	// The process's profile always covers both eyes when the layer had two.
	(void)u_foveation_angular_publish_profile(&sc->image_maps.config, have_stereo ? &stereo : &target,
	                                          have_stereo ? 2 : view_count, &history, revision, NULL);
	const uint32_t outcome = 2u << ((bound ? 1 : 0) + (published ? 2 : 0));
	if (!(sc->image_maps.reported & outcome)) {
		sc->image_maps.reported |= outcome;
		oxr_log(log, "Image maps: swapchain %ux%u array %u, %u view(s) of %dx%d: map %s, profile %s", sc->width,
		        sc->height, sc->array_layer_count, view_count, target.views[0].width, target.views[0].height,
		        bound ? "bound" : "not bound", published ? "published" : "not published");
	}
}
#endif // OXR_HAVE_MNDX_foveation_metal

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrUpdateSwapchainFB(XrSwapchain swapchain, const XrSwapchainStateBaseHeaderFB *state)
{
	OXR_TRACE_MARKER();

	struct oxr_swapchain *sc;
	struct oxr_logger log;
	OXR_VERIFY_SWAPCHAIN_AND_INIT_LOG(&log, swapchain, sc, "xrUpdateSwapchainFB");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sc->sess);
	OXR_VERIFY_ARG_NOT_NULL(&log, state);

#ifdef OXR_HAVE_FB_foveation
	if (state->type == XR_TYPE_SWAPCHAIN_STATE_FOVEATION_FB) {
		struct oxr_instance *inst = sc->sess->sys->inst;
		if (!inst->extensions.FB_foveation) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "XrSwapchainStateFoveationFB requires XR_FB_foveation");
		}
		if (!sc->foveation_capable) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "Swapchain was not created with XrSwapchainCreateInfoFoveationFB");
		}

		const XrSwapchainStateFoveationFB *foveation = (const XrSwapchainStateFoveationFB *)state;
		if (foveation->flags != 0) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "XrSwapchainStateFoveationFB::flags must be zero");
		}

		struct oxr_foveation_profile *fp;
		OXR_VERIFY_FOVEATION_PROFILE_AND_INIT_LOG(&log, foveation->profile, fp, "xrUpdateSwapchainFB");
		if (fp->sess != sc->sess) {
			return oxr_error(&log, XR_ERROR_HANDLE_INVALID,
			                 "Foveation profile belongs to a different session");
		}

#ifdef OXR_HAVE_MNDX_foveation_metal
		if (fp->angular) {
			// Angular profiles never select maps for the application to render with;
			// they publish maps on the swapchain's images for the graphics driver.
			XrResult ret = image_maps_start(&log, sc, fp);
			if (XR_SUCCEEDED(ret)) {
				sc->foveation_source_profile = foveation->profile;
				return oxr_session_success_result(sc->sess);
			}
			return ret;
		}
		oxr_swapchain_image_maps_clear(sc);
#endif

#ifdef OXR_HAVE_META_foveation_eye_tracked
		const bool old_eye_tracked =
		    sc->has_foveation_state && sc->foveation_request.enabled && sc->foveation_request.eye_tracked;
		const bool new_eye_tracked = fp->request.enabled && fp->request.eye_tracked;
		bool acquired_eye_tracking = false;
		bool gaze_valid = false;
#endif

		/*
		 * This copy is the important lifetime boundary: the profile may be
		 * destroyed immediately after this call without changing the
		 * effective swapchain foveation parameters.
		 */
		struct xrt_foveation_state xrt_state = {0};
		if (!oxr_foveation_request_to_xrt(&fp->request, &xrt_state)) {
			return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE,
			                 "Failed to resolve foveation profile to backend-neutral state");
		}

		if (xrt_state.enabled) {
			if (sc->swapchain == NULL || sc->swapchain->set_foveation == NULL ||
			    (sc->swapchain->foveation_capabilities & XRT_FOVEATION_CAPABILITY_FIXED) == 0) {
				return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
				                 "Graphics swapchain has no foveation rendering transport");
			}
			if (xrt_state.eye_tracked &&
			    (sc->swapchain->foveation_capabilities & XRT_FOVEATION_CAPABILITY_EYE_TRACKED) == 0) {
				return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
				                 "Graphics swapchain cannot consume eye-tracked foveation centres");
			}
		}

#ifdef OXR_HAVE_META_foveation_eye_tracked
		if (new_eye_tracked && !old_eye_tracked) {
			XrResult acquire_result = eye_tracking_acquire(&log, sc->sess);
			if (XR_FAILED(acquire_result)) {
				return acquire_result;
			}
			acquired_eye_tracking = true;
		}
#endif

		/*
		 * Resolve the renderer-facing centre entirely inside the runtime.
		 * META uses the private eye-gaze space above; applications do not
		 * need XR_EXT_eye_gaze_interaction. If tracking is temporarily
		 * invalid, render with a safe fixed-centre fallback while reporting
		 * the META state as invalid.
		 */
		if (xrt_state.enabled) {
			struct xrt_fov fovs[XRT_MAX_VIEWS] = {0};
			uint32_t view_count = 0;
			if (!get_current_view_fovs(sc->sess, fovs, &view_count)) {
#ifdef OXR_HAVE_META_foveation_eye_tracked
				if (acquired_eye_tracking) {
					eye_tracking_release(sc->sess);
				}
#endif
				return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE,
				                 "Failed to query HMD view FOVs for foveation");
			}

#ifdef OXR_HAVE_META_foveation_eye_tracked
			if (xrt_state.eye_tracked) {
				// Reuse the FOVs already queried for this update. On an IPC
				// client, querying them again would repeat a service round trip.
				gaze_valid = sample_eye_tracked_centres(sc->sess, fovs, view_count, &xrt_state);
				if (!gaze_valid && !oxr_foveation_resolve_fixed_centres(fovs, view_count, &xrt_state)) {
					if (acquired_eye_tracking) {
						eye_tracking_release(sc->sess);
					}
					return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE,
					                 "Failed to resolve eye-tracked foveation fallback");
				}
			} else
#endif
			    if (!oxr_foveation_resolve_fixed_centres(fovs, view_count, &xrt_state)) {
#ifdef OXR_HAVE_META_foveation_eye_tracked
				if (acquired_eye_tracking) {
					eye_tracking_release(sc->sess);
				}
#endif
				return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE,
				                 "Failed to resolve fixed foveation centres");
			}
		}

		/*
		 * A concrete graphics client may consume the resolved state here.
		 * Backends that have no application-rendering transport leave this
		 * callback NULL; the extension remains default-OFF until an enabled
		 * build has a complete graphics-API path.
		 */
		if (sc->swapchain != NULL && sc->swapchain->set_foveation != NULL) {
			xrt_result_t xret = xrt_swapchain_set_foveation(sc->swapchain, &xrt_state);
			if (xret != XRT_SUCCESS) {
#ifdef OXR_HAVE_META_foveation_eye_tracked
				if (acquired_eye_tracking) {
					eye_tracking_release(sc->sess);
				}
#endif
				return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE,
				                 "Graphics backend rejected foveation state (%d)", (int)xret);
			}
		}

		sc->foveation_request = fp->request;
		sc->has_foveation_state = true;
		sc->foveation_source_profile = foveation->profile;

#ifdef OXR_HAVE_META_foveation_eye_tracked
		if (new_eye_tracked) {
			store_eye_tracked_state(sc->sess, &xrt_state, gaze_valid);
		}
		if (old_eye_tracked && !new_eye_tracked) {
			eye_tracking_release(sc->sess);
		}
#endif
		return oxr_session_success_result(sc->sess);
	}
#endif

	return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
	                 "Unsupported XrSwapchainStateBaseHeaderFB structure type %d", state->type);
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrGetSwapchainStateFB(XrSwapchain swapchain, XrSwapchainStateBaseHeaderFB *state)
{
	OXR_TRACE_MARKER();

	struct oxr_swapchain *sc;
	struct oxr_logger log;
	OXR_VERIFY_SWAPCHAIN_AND_INIT_LOG(&log, swapchain, sc, "xrGetSwapchainStateFB");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sc->sess);
	OXR_VERIFY_ARG_NOT_NULL(&log, state);

#ifdef OXR_HAVE_FB_foveation
	if (state->type == XR_TYPE_SWAPCHAIN_STATE_FOVEATION_FB) {
		struct oxr_instance *inst = sc->sess->sys->inst;
		if (!inst->extensions.FB_foveation) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "XrSwapchainStateFoveationFB requires XR_FB_foveation");
		}
		if (!sc->foveation_capable) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "Swapchain was not created with XrSwapchainCreateInfoFoveationFB");
		}

		XrSwapchainStateFoveationFB *foveation = (XrSwapchainStateFoveationFB *)state;
		foveation->flags = 0;
		/*
		 * The effective parameters are stored independently. If the source
		 * profile has since been destroyed, return XR_NULL_HANDLE rather than
		 * exposing a stale/invalid handle.
		 */
		foveation->profile = sc->foveation_source_profile;
		return oxr_session_success_result(sc->sess);
	}
#endif

	return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
	                 "Unsupported XrSwapchainStateBaseHeaderFB structure type %d", state->type);
}
#endif // OXR_HAVE_FB_swapchain_update_state


#ifdef OXR_HAVE_META_foveation_eye_tracked
XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrGetFoveationEyeTrackedStateMETA(XrSession session, XrFoveationEyeTrackedStateMETA *foveationState)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrGetFoveationEyeTrackedStateMETA");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, foveationState, XR_TYPE_FOVEATION_EYE_TRACKED_STATE_META);

	if (foveationState->next != NULL) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "XrFoveationEyeTrackedStateMETA::next must be NULL");
	}

	for (uint32_t i = 0; i < XR_FOVEATION_CENTER_SIZE_META; ++i) {
		foveationState->foveationCenter[i] = sess->eye_tracked_foveation.center[i];
	}
	foveationState->flags = sess->eye_tracked_foveation.valid ? XR_FOVEATION_EYE_TRACKED_STATE_VALID_BIT_META : 0;

	return oxr_session_success_result(sess);
}
#endif // OXR_HAVE_META_foveation_eye_tracked


#ifdef OXR_HAVE_MNDX_foveation_metal
static XrResult
foveation_metal_state(XrSwapchain swapchain,
                      uint32_t viewIndex,
                      uint32_t arrayLayer,
                      XrFoveationMetalStateMNDX *state,
                      bool select,
                      uint32_t width,
                      uint32_t height)
{
	OXR_TRACE_MARKER();

	struct oxr_swapchain *sc;
	struct oxr_logger log;
	OXR_VERIFY_SWAPCHAIN_AND_INIT_LOG(&log, swapchain, sc,
	                                  select ? "xrGetFoveationMetalStateMNDX" : "xrLookupFoveationMetalStateMNDX");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sc->sess);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, state, XR_TYPE_FOVEATION_METAL_STATE_MNDX);

	if (sc->sess->gfx_ext != OXR_SESSION_GRAPHICS_EXT_METAL) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "xrGetFoveationMetalStateMNDX requires a Metal session");
	}
	if (arrayLayer >= sc->array_layer_count) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "arrayLayer %u is outside swapchain array size %u",
		                 arrayLayer, sc->array_layer_count);
	}

	if (select || (width == 0 && height == 0)) {
		width = sc->width;
		height = sc->height;
	}
	if (width == 0 || height == 0 || width > 16384 || height > 16384) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Invalid Metal lookup target extent");
	}

	struct xrt_device *head = GET_STATIC_XDEV_BY_ROLE(sc->sess->sys, head);
	if (head == NULL || head->hmd == NULL || viewIndex >= head->hmd->view_count) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "viewIndex %u is not valid for this system",
		                 viewIndex);
	}
	if (sc->swapchain == NULL || sc->swapchain->set_foveation == NULL) {
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED, "Metal swapchain has no foveation transport");
	}

	struct xrt_swapchain_metal *xscm = xrt_swapchain_metal(sc->swapchain);
	struct xrt_metal_foveation_state native = {0};
	xrt_result_t xret = XRT_ERROR_NOT_IMPLEMENTED;

	XrFoveationMetalPackedStateMNDX *packed = NULL;
	if (state->next != NULL) {
		XrBaseOutStructure *next = (XrBaseOutStructure *)state->next;
		if (next->type != XR_TYPE_FOVEATION_METAL_PACKED_STATE_MNDX) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "Unsupported XrFoveationMetalStateMNDX::next type %d", next->type);
		}
		packed = (XrFoveationMetalPackedStateMNDX *)state->next;
		if (packed->viewCount == 0 || packed->viewCount > XRT_MAX_VIEWS || packed->views == NULL) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Invalid packed Metal foveation view list");
		}

		uint32_t layout_flags = 0;
		if (packed->next != NULL) {
			const XrFoveationMetalImageLayoutMNDX *image_layout =
			    (const XrFoveationMetalImageLayoutMNDX *)packed->next;
			if (image_layout->type != XR_TYPE_FOVEATION_METAL_IMAGE_LAYOUT_MNDX ||
			    image_layout->next != NULL) {
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
				                 "Unsupported XrFoveationMetalPackedStateMNDX::next type %d",
				                 image_layout->type);
			}
			if (image_layout->verticalFlip) {
				layout_flags |= XRT_METAL_FOVEATION_VIEW_VERTICAL_FLIP;
			}
		}

		struct xrt_metal_foveation_view_layout layouts[XRT_MAX_VIEWS] = {0};
		for (uint32_t i = 0; i < packed->viewCount; ++i) {
			const XrFoveationMetalViewMNDX *view = &packed->views[i];
			if (view->viewIndex >= head->hmd->view_count || view->imageRect.offset.x < 0 ||
			    view->imageRect.offset.y < 0 || view->imageRect.extent.width <= 0 ||
			    view->imageRect.extent.height <= 0 ||
			    (uint64_t)view->imageRect.offset.x + (uint32_t)view->imageRect.extent.width > width ||
			    (uint64_t)view->imageRect.offset.y + (uint32_t)view->imageRect.extent.height > height) {
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
				                 "Invalid packed Metal foveation view %u", i);
			}
			layouts[i] = (struct xrt_metal_foveation_view_layout){
			    .view_index = view->viewIndex,
			    .offset_x = view->imageRect.offset.x,
			    .offset_y = view->imageRect.offset.y,
			    .width = (uint32_t)view->imageRect.extent.width,
			    .height = (uint32_t)view->imageRect.extent.height,
			    .flags = layout_flags,
			};
		}
		if (select) {
			xret = xrt_swapchain_metal_get_packed_foveation_state(xscm, layouts, packed->viewCount,
			                                                      arrayLayer, &native);
		} else {
			xret = xrt_swapchain_metal_lookup_packed_foveation_state(xscm, layouts, packed->viewCount,
			                                                         arrayLayer, width, height, &native);
		}
	} else if (select) {
		xret = xrt_swapchain_metal_get_foveation_state(xscm, viewIndex, arrayLayer, &native);
	} else {
		const struct xrt_metal_foveation_view_layout layout = {
		    .view_index = viewIndex,
		    .width = width,
		    .height = height,
		};
		xret = xrt_swapchain_metal_lookup_packed_foveation_state(xscm, &layout, 1, arrayLayer, width, height,
		                                                         &native);
	}
	if (xret == XRT_ERROR_NOT_IMPLEMENTED) {
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "Metal foveation state is not currently available");
	}
	if (xret != XRT_SUCCESS) {
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE, "Metal foveation state query failed (%d)", (int)xret);
	}

	state->foveationEnabled = native.enabled ? XR_TRUE : XR_FALSE;
	state->rasterizationRateMap = native.rasterization_rate_map;
	state->physicalWidth = native.physical_width;
	state->physicalHeight = native.physical_height;
	state->revision = native.revision;

	if (packed != NULL) {
		if (native.sample_count > XR_MNDX_FOVEATION_METAL_RATE_SAMPLE_COUNT ||
		    native.compositor_map.boundary_count > XR_MNDX_FOVEATION_METAL_MAP_BOUNDARY_COUNT) {
			return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE,
			                 "Runtime Metal foveation map exceeds transport limits");
		}
		packed->horizontalSampleCount = native.sample_count;
		packed->verticalSampleCount = native.sample_count;
		memcpy(packed->horizontalSampleRates, native.horizontal_rates, native.sample_count * sizeof(float));
		memcpy(packed->verticalSampleRates, native.vertical_rates, native.sample_count * sizeof(float));
		packed->boundaryCount = native.compositor_map.boundary_count;
		memcpy(packed->x, native.compositor_map.x, native.compositor_map.boundary_count * sizeof(float));
		memcpy(packed->y, native.compositor_map.y, native.compositor_map.boundary_count * sizeof(float));
	}
	return oxr_session_success_result(sc->sess);
}
XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrGetFoveationMetalStateMNDX(XrSwapchain swapchain,
                                 uint32_t viewIndex,
                                 uint32_t arrayLayer,
                                 XrFoveationMetalStateMNDX *state)
{
	return foveation_metal_state(swapchain, viewIndex, arrayLayer, state, true, 0, 0);
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrLookupFoveationMetalStateMNDX(XrSwapchain swapchain,
                                    uint32_t viewIndex,
                                    uint32_t arrayLayer,
                                    XrFoveationMetalStateMNDX *state)
{
	return foveation_metal_state(swapchain, viewIndex, arrayLayer, state, false, 0, 0);
}
XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrLookupFoveationMetalStateForExtentMNDX(XrSwapchain swapchain,
                                             uint32_t viewIndex,
                                             uint32_t arrayLayer,
                                             uint32_t width,
                                             uint32_t height,
                                             XrFoveationMetalStateMNDX *state)
{
	if (width == 0 || height == 0) {
		return XR_ERROR_VALIDATION_FAILURE;
	}
	return foveation_metal_state(swapchain, viewIndex, arrayLayer, state, false, width, height);
}
#endif // OXR_HAVE_MNDX_foveation_metal

#ifdef OXR_HAVE_MNDX_foveation_metal
XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrLookupFoveationMetalAngularStateMNDX(XrFoveationProfileFB profile,
                                           const XrFoveationMetalAngularLookupInfoMNDX *info,
                                           XrFoveationMetalStateMNDX *state)
{
	struct oxr_foveation_profile *fp;
	struct oxr_logger log;
	OXR_VERIFY_FOVEATION_PROFILE_AND_INIT_LOG(&log, profile, fp, "xrLookupFoveationMetalAngularStateMNDX");
	OXR_VERIFY_SESSION_NOT_LOST(&log, fp->sess);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, info, XR_TYPE_FOVEATION_METAL_ANGULAR_LOOKUP_INFO_MNDX);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, state, XR_TYPE_FOVEATION_METAL_STATE_MNDX);
	if (!fp->sess->sys->inst->extensions.MNDX_foveation_metal || !fp->angular)
		return XR_ERROR_FEATURE_UNSUPPORTED;
	if (info->next || info->referenceViewIndex >= 2)
		return XR_ERROR_VALIDATION_FAILURE;
	XrFoveationMetalAngularDiagnosticsMNDX *diag = state->next;
	if (diag && (diag->type != XR_TYPE_FOVEATION_METAL_ANGULAR_DIAGNOSTICS_MNDX || diag->next))
		return XR_ERROR_VALIDATION_FAILURE;
	struct u_foveation_angular_target target = {.width = info->width, .height = info->height};
	for (unsigned i = 0; i < 2; ++i) {
		const XrFoveationMetalAngularViewMNDX *v = &info->views[i];
		target.views[i] = (struct u_foveation_angular_view){v->imageRect.offset.x,
		                                                    v->imageRect.offset.y,
		                                                    v->imageRect.extent.width,
		                                                    v->imageRect.extent.height,
		                                                    v->fov.angleLeft,
		                                                    v->fov.angleRight,
		                                                    v->fov.angleUp,
		                                                    v->fov.angleDown};
	}
	if (!u_foveation_angular_target_valid(&target))
		return XR_ERROR_VALIDATION_FAILURE;
	float yaw = 0, pitch = 0;
	bool valid = angular_gaze(&log, fp->sess, fp->angular_eye_tracked, &fp->angular_eye_acquired, &target,
	                          info->referenceViewIndex, &yaw, &pitch);
	struct m_metal_foveation_angular_result result = {0};
	if (!m_metal_foveation_angular_lookup(fp->angular, &target, valid, yaw, pitch, diag != NULL, &result))
		return XR_ERROR_RUNTIME_FAILURE;
	state->foveationEnabled = XR_TRUE;
	state->rasterizationRateMap = result.map;
	state->physicalWidth = result.width;
	state->physicalHeight = result.height;
	state->revision = result.revision;
	// Also the process's profile, for a driver behind an API copy (OpenGL through an
	// OpenVR layer into this D3D11 session, for example).
	(void)u_foveation_angular_publish_profile(&fp->angular_config, &target, 2, &result.history,
	                                          os_monotonic_get_ns(), NULL);
	if (diag) {
		diag->gazeValid = valid;
		diag->hasGaze = result.history.have_gaze;
		diag->yawDegrees = result.history.have_gaze ? result.history.yaw : 0;
		diag->pitchDegrees = result.history.have_gaze ? result.history.pitch : 0;
		diag->buildCount = result.builds;
		diag->cacheCount = result.cache_count;
		memcpy(diag->horizontalSampleRates, result.recipe.horizontal, sizeof(diag->horizontalSampleRates));
		memcpy(diag->verticalSampleRates, result.recipe.vertical, sizeof(diag->verticalSampleRates));
	}
	return oxr_session_success_result(fp->sess);
}
#endif
