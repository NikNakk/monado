// Copyright 2018-2024, Collabora, Ltd.
// Copyright 2023-2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Helper functions for device role getting.
 * @ingroup oxr_main
 */

#pragma once

#include "oxr_objects.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 *
 * Static device roles.
 *
 */

// clang-format off
static inline struct xrt_device *get_static_role_head(struct oxr_system *sys) { return sys->xsysd->static_roles.head; }
static inline struct xrt_device *get_static_role_eyes(struct oxr_system *sys) { return sys->xsysd->static_roles.eyes; }
static inline struct xrt_device *get_static_role_face(struct oxr_system* sys) { return sys->xsysd->static_roles.face; }
static inline struct xrt_device *get_static_role_body(struct oxr_system* sys) { return sys->xsysd->static_roles.body; }
static inline struct xrt_device *get_static_role_hand_tracking_unobstructed_left(struct oxr_system* sys) { return sys->xsysd->static_roles.hand_tracking.unobstructed.left; }
static inline struct xrt_device *get_static_role_hand_tracking_unobstructed_right(struct oxr_system* sys) { return sys->xsysd->static_roles.hand_tracking.unobstructed.right; }
static inline struct xrt_device *get_static_role_hand_tracking_conforming_left(struct oxr_system* sys) { return sys->xsysd->static_roles.hand_tracking.conforming.left; }
static inline struct xrt_device *get_static_role_hand_tracking_conforming_right(struct oxr_system* sys) { return sys->xsysd->static_roles.hand_tracking.conforming.right; }
// clang-format on

#define GET_STATIC_XDEV_BY_ROLE(SYS, ROLE) (get_static_role_##ROLE((SYS)))


#ifdef __cplusplus
}
#endif
