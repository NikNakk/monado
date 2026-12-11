// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "xrt/xrt_defines.h"

struct xrt_device;

struct psvr2_eye_fit
{
	struct xrt_vec2 offset_mm[2]; // Eye centre relative to its lens. +X right, +Y up from the wearer's view.
	float lens_spacing_mm;
	uint32_t valid_eyes; // Bit 0 left, bit 1 right.
};

/*! Get the latest lens and fit data when the caller holds an eye-tracking feature reference. */
bool
psvr2_get_eye_fit(struct xrt_device *xdev, struct psvr2_eye_fit *out);
