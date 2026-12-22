// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Experimental Metal transport companion for XR_FB_foveation.
 *
 * Versions 1..4 expose the Metal rasterization-rate map for standard FB policy.
 * Version 5 additionally preserves the legacy DXMT angular policy for borrowed
 * intermediate maps; it never changes standard FB policy or selects composition.
 */

#ifndef XR_MNDX_FOVEATION_METAL_H
#define XR_MNDX_FOVEATION_METAL_H 1

#include "openxr_extension_helpers.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XR_MNDX_foveation_metal 1
#define XR_MNDX_foveation_metal_SPEC_VERSION 7
#define XR_MNDX_FOVEATION_METAL_EXTENSION_NAME "XR_MNDX_foveation_metal"
#define XR_MNDX_FOVEATION_METAL_RATE_SAMPLE_COUNT 16
#define XR_MNDX_FOVEATION_METAL_MAP_BOUNDARY_COUNT 129

XR_STRUCT_ENUM(XR_TYPE_FOVEATION_METAL_STATE_MNDX, 0x7fff5057);
XR_STRUCT_ENUM(XR_TYPE_FOVEATION_METAL_PACKED_STATE_MNDX, 0x7fff5058);
XR_STRUCT_ENUM(XR_TYPE_FOVEATION_METAL_IMAGE_LAYOUT_MNDX, 0x7fff5059);

/*!
 * Renderer-facing state for the currently applied XR_FB_foveation profile.
 *
 * rasterizationRateMap is an id<MTLRasterizationRateMap> represented as an
 * opaque pointer, consistent with XR_KHR_metal_enable's opaque Metal handles.
 * The object is owned by the runtime. Applications must not release it.
 * The returned pointer remains valid at least until a later successful
 * xrUpdateSwapchainFB changes the revision, or until the XrSwapchain is
 * destroyed. Applications should query again after updating foveation state.
 * The runtime keeps the most recently returned map alive until the next query
 * for the same array layer, so a map returned before a revision change is not
 * freed underneath an application that has not queried again yet.
 *
 * physicalWidth/physicalHeight describe the rasterized extent for this array
 * layer. They are the dimensions appropriate for the physical-coordinate
 * render region when foveationEnabled is XR_TRUE.
 */
typedef struct XrFoveationMetalStateMNDX {
    XrStructureType       type;
    void* XR_MAY_ALIAS    next;
    XrBool32              foveationEnabled;
    void* XR_MAY_ALIAS    rasterizationRateMap;
    uint32_t              physicalWidth;
    uint32_t              physicalHeight;
    uint32_t              revision;
} XrFoveationMetalStateMNDX;

/*!
 * One OpenXR view packed into a rectangle of the Metal render target.
 */
typedef struct XrFoveationMetalViewMNDX {
    uint32_t    viewIndex;
    XrRect2Di  imageRect;
} XrFoveationMetalViewMNDX;

/*!
 * Optional input/output structure chained to XrFoveationMetalStateMNDX::next.
 *
 * On input, viewCount/views describe all OpenXR views rendered into one
 * swapchain array layer. On output, the sample-rate arrays are the exact
 * descriptor recipe used to construct rasterizationRateMap, and x/y are the
 * matching logical-to-physical mapping. This supports multi-process clients
 * which cannot share a process-local MTLRasterizationRateMap object.
 */
typedef struct XrFoveationMetalPackedStateMNDX {
    XrStructureType                    type;
    void* XR_MAY_ALIAS                 next;
    uint32_t                           viewCount;
    const XrFoveationMetalViewMNDX*    views;
    uint32_t                           horizontalSampleCount;
    uint32_t                           verticalSampleCount;
    float                              horizontalSampleRates[XR_MNDX_FOVEATION_METAL_RATE_SAMPLE_COUNT];
    float                              verticalSampleRates[XR_MNDX_FOVEATION_METAL_RATE_SAMPLE_COUNT];
    uint32_t                           boundaryCount;
    float                              x[XR_MNDX_FOVEATION_METAL_MAP_BOUNDARY_COUNT];
    float                              y[XR_MNDX_FOVEATION_METAL_MAP_BOUNDARY_COUNT];
} XrFoveationMetalPackedStateMNDX;

/*!
 * Optional input structure chained to XrFoveationMetalPackedStateMNDX::next.
 * Spec version 3.
 *
 * verticalFlip declares that the application stores each packed view
 * vertically mirrored within its imageRect, and will submit it with
 * XR_COMPOSITION_LAYER_IMAGE_LAYOUT_VERTICAL_FLIP_BIT_FB or an equivalent
 * inverted projection. This is the case for OpenGL-style renderers such as
 * ANGLE drawing into a Metal texture. The runtime then mirrors each view's
 * vertical foveation centre within its rectangle, so the full-rate region is
 * placed over the content that will be displayed at the gaze or fixed centre.
 * It does not change how the returned map or mapping is expressed: both stay
 * in the texture's own top-left-origin coordinates.
 */
typedef struct XrFoveationMetalImageLayoutMNDX {
    XrStructureType       type;
    const void* XR_MAY_ALIAS next;
    XrBool32              verticalFlip;
} XrFoveationMetalImageLayoutMNDX;

/*!
 * Return the current Metal render state for one view and swapchain array layer.
 *
 * viewIndex identifies the XrView whose foveation centre is required. It is
 * independent of arrayLayer: applications commonly use separate per-eye
 * swapchains where both eyes render to array layer zero.
 *
 * If XrFoveationMetalPackedStateMNDX is chained to state->next, viewIndex is
 * ignored and the runtime returns one map covering the supplied packed view
 * rectangles.
 *
 * Every call selects the returned map for arrayLayer. The next successful
 * xrReleaseSwapchainImage on this swapchain binds the current selection of
 * every array layer to the released image, and the compositor samples that
 * image with exactly that map whenever it is submitted, including when it is
 * submitted again later without being rendered again. A result with
 * foveationEnabled XR_FALSE, a failed call, or disabling foveation through
 * xrUpdateSwapchainFB clears the selection, so subsequently released images
 * are sampled unfoveated until a map is queried again. Query before releasing
 * the image the map applies to, and do not query a map for a later image while
 * an earlier image rendered with a different map is still waited.
 *
 * Call after xrUpdateSwapchainFB and before encoding the Metal render pass
 * which targets this swapchain. A revision change means the returned map may
 * differ from the previous call. A revision change invalidates previously
 * returned borrowed pointers for future encoding; query again before encoding
 * subsequent render passes. Metal retains resources referenced by already
 * encoded command buffers, so submitted work remains safe.
 */
typedef XrResult (XRAPI_PTR *PFN_xrGetFoveationMetalStateMNDX)(
    XrSwapchain swapchain,
    uint32_t viewIndex,
    uint32_t arrayLayer,
    XrFoveationMetalStateMNDX* state);

/*!
 * Spec version 4: borrow the same map without selecting it for composition.
 * This supports intermediate stay-warped rendering followed by ordinary final
 * output. Successful and failed lookups never change a layer's compositor
 * selection or an existing released-image binding. A borrowed map remains
 * alive until the next successful lookup for this array layer or swapchain
 * destruction; selecting queries have an independent lifetime. The caller
 * must retain the Metal object for use beyond that boundary.
 *
 * Arguments and packed-view/image-layout chains match the selecting query.
 * This entry point uses the swapchain extent. For intermediate targets use
 * xrLookupFoveationMetalStateForExtentMNDX.
 */
typedef XrResult (XRAPI_PTR *PFN_xrLookupFoveationMetalStateMNDX)(
    XrSwapchain swapchain,
    uint32_t viewIndex,
    uint32_t arrayLayer,
    XrFoveationMetalStateMNDX* state);

/*!
 * Version 4: non-selecting lookup at a scene target's extent, independent of
 * the swapchain extent. width/height must be 1..16384; view rectangles are in
 * target pixels. The policy/view indices still belong to this swapchain.
 * Same per-array-layer borrowed lifetime as xrLookupFoveationMetalStateMNDX.
 * No target images are allocated and no compositor selection is changed.
 */
typedef XrResult (XRAPI_PTR *PFN_xrLookupFoveationMetalStateForExtentMNDX)(
    XrSwapchain swapchain, uint32_t viewIndex, uint32_t arrayLayer,
    uint32_t width, uint32_t height, XrFoveationMetalStateMNDX* state);

/* Version 5: optional angular policy for non-selecting intermediate maps.
 * Chain to XrFoveationProfileCreateInfoFB (no other policy chain). The profile
 * cannot be applied to a swapchain: only the lookup below consumes it.
 * Requires a Metal session and, for eyeTracked, META_foveation_eye_tracked.
 * Rates are separable 64 x 32 smoothstep samples in each render view's FOV.
 * Centres use 0.6*step hysteresis, round to step, clamp to +/-45 degrees.
 * Missing gaze holds the last centre for 30 successful lookups, then uses
 * fixed 20/35-degree core/edge radii. eyeTracked=false uses that fixed policy.
 * The profile caches 256 maps, flushing on the next miss at capacity.
 */
XR_STRUCT_ENUM(XR_TYPE_FOVEATION_METAL_ANGULAR_PROFILE_CREATE_INFO_MNDX, 0x7fff505a);
XR_STRUCT_ENUM(XR_TYPE_FOVEATION_METAL_ANGULAR_LOOKUP_INFO_MNDX, 0x7fff505b);
XR_STRUCT_ENUM(XR_TYPE_FOVEATION_METAL_ANGULAR_DIAGNOSTICS_MNDX, 0x7fff505c);
typedef struct XrFoveationMetalAngularProfileCreateInfoMNDX {
 XrStructureType type; const void* XR_MAY_ALIAS next;
 float peripheralRate; /* finite, .1..1 */
 float coreAngleDegrees; /* >=1 */
 float transitionAngleDegrees; /* >=core+1 */
 float gazeStepDegrees; /* .25..10 */
 XrBool32 eyeTracked;
} XrFoveationMetalAngularProfileCreateInfoMNDX;
/* Version 6: optional shape chain on AngularProfileCreateInfoMNDX. Absent
 * means legacy smoothstep, preserving every v5 field and default. Gaussian
 * sigma is in degrees (.25..180); gaze filtering/cache/rendering are unchanged.
 * Gaussian-core uses the existing active core (20 degrees for fixed mode).
 * Missing tracked gaze uses the original 20/35 smoothstep until valid/held
 * gaze is available. Fixed-mode alternatives retain their selected shape.
 */
XR_STRUCT_ENUM(XR_TYPE_FOVEATION_METAL_ANGULAR_SHAPE_CREATE_INFO_MNDX, 0x7fff505d);
typedef enum XrFoveationMetalAngularShapeMNDX {
 XR_FOVEATION_METAL_ANGULAR_SHAPE_SMOOTHSTEP_MNDX = 0,
 XR_FOVEATION_METAL_ANGULAR_SHAPE_GAUSSIAN_CLAMPED_MNDX = 1,
 XR_FOVEATION_METAL_ANGULAR_SHAPE_GAUSSIAN_FLOOR_MNDX = 2,
 XR_FOVEATION_METAL_ANGULAR_SHAPE_GAUSSIAN_CORE_MNDX = 3,
 XR_FOVEATION_METAL_ANGULAR_SHAPE_MAX_ENUM_MNDX = 0x7fffffff
} XrFoveationMetalAngularShapeMNDX;
typedef struct XrFoveationMetalAngularShapeCreateInfoMNDX {
 XrStructureType type; const void* XR_MAY_ALIAS next;
 XrFoveationMetalAngularShapeMNDX shape;
 float sigmaDegrees;
} XrFoveationMetalAngularShapeCreateInfoMNDX;
/* fov.angleUp < fov.angleDown declares a vertically flipped image, as in a
 * projection layer: the first row of imageRect is the bottom of the view.
 * Runtimes before this was accepted return XR_ERROR_VALIDATION_FAILURE.
 */
typedef struct XrFoveationMetalAngularViewMNDX {
 XrRect2Di imageRect;
 XrFovf fov;
} XrFoveationMetalAngularViewMNDX;
typedef struct XrFoveationMetalAngularLookupInfoMNDX {
 XrStructureType type; const void* XR_MAY_ALIAS next;
 uint32_t width, height; /* 1..16384 */
 uint32_t referenceViewIndex;
 XrFoveationMetalAngularViewMNDX views[2]; /* actual render FOVs, may overlap */
} XrFoveationMetalAngularLookupInfoMNDX;
typedef struct XrFoveationMetalAngularDiagnosticsMNDX {
 XrStructureType type; void* XR_MAY_ALIAS next;
 XrBool32 gazeValid, hasGaze;
 float yawDegrees, pitchDegrees;
 uint32_t buildCount, cacheCount;
 float horizontalSampleRates[64], verticalSampleRates[32];
} XrFoveationMetalAngularDiagnosticsMNDX;
/* Runtime-owned native Metal object; borrowed until next successful lookup on
 * this profile or profile destruction. Retain for longer use. No compositor
 * selection or swapchain state changes. Failure preserves history and borrow.
 * state.next may point to angular diagnostics only; previous structs unchanged.
 * Normalized runtime gaze of referenceViewIndex is interpreted through views[0]
 * render FOV, matching the legacy DXMT angular policy. No raw gaze ray exposed.
 */
typedef XrResult (XRAPI_PTR *PFN_xrLookupFoveationMetalAngularStateMNDX)(
 XrFoveationProfileFB profile, const XrFoveationMetalAngularLookupInfoMNDX* info,
 XrFoveationMetalStateMNDX* state);

#ifdef __cplusplus
}
#endif

#endif
