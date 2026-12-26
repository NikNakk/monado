// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Which macOS display belongs to the headset. Free of AppKit, so it can be tested without one.
 * @author Nick Kennedy
 * @ingroup comp_main
 */
#pragma once

#include "xrt/xrt_defines.h"
#include "xrt/xrt_device.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

#ifdef __cplusplus
extern "C" {
#endif

//! EDID vendor "SNY".
#define COMP_MACOS_EDID_VENDOR_SONY 0x4DD9
//! PSVR (2016) in VR mode.
#define COMP_MACOS_EDID_PRODUCT_PSVR 0x0704
//! The PSVR processor unit while it passes HDMI through to the TV. Some units are reported to keep it in VR mode.
#define COMP_MACOS_EDID_PRODUCT_PSVR_BOX 0xB403

//! The head device, as far as choosing its display is concerned.
enum comp_macos_headset
{
	COMP_MACOS_HEADSET_OTHER, //!< Simulated, remote or unknown: use any headset display.
	COMP_MACOS_HEADSET_PSVR,
	COMP_MACOS_HEADSET_PSVR2,
};

struct comp_macos_display_id
{
	const char *name;
	uint32_t vendor, product;
	size_t width;
};

static inline enum comp_macos_headset
comp_macos_headset_from_xdev(const struct xrt_device *xdev)
{
	if (xdev == NULL) {
		return COMP_MACOS_HEADSET_OTHER;
	}
	if (xdev->name == XRT_DEVICE_PSVR2) {
		return COMP_MACOS_HEADSET_PSVR2;
	}
	// The PSVR driver has no device name of its own.
	if (xdev->name == XRT_DEVICE_GENERIC_HMD && strcmp(xdev->str, "PS VR Headset") == 0) {
		return COMP_MACOS_HEADSET_PSVR;
	}
	return COMP_MACOS_HEADSET_OTHER;
}

//! The PSVR's own display, which only exists in VR mode.
static inline bool
comp_macos_display_is_psvr(uint32_t vendor, uint32_t product)
{
	return vendor == COMP_MACOS_EDID_VENDOR_SONY && product == COMP_MACOS_EDID_PRODUCT_PSVR;
}

//! How well a display suits the headset: 0 is not at all, higher is better.
static inline int
comp_macos_headset_display_rank(enum comp_macos_headset headset, const struct comp_macos_display_id *display)
{
	const bool psvr = comp_macos_display_is_psvr(display->vendor, display->product);
	const bool psvr_box =
	    display->vendor == COMP_MACOS_EDID_VENDOR_SONY && display->product == COMP_MACOS_EDID_PRODUCT_PSVR_BOX;

	if (headset != COMP_MACOS_HEADSET_PSVR) {
		if (display->name != NULL && strcasecmp(display->name, "PS VR2") == 0) {
			return 3;
		}
		if (display->width == 4000) {
			return 2;
		}
		// Never the box here: without the PSVR driver it is showing a TV picture.
		return headset == COMP_MACOS_HEADSET_OTHER && psvr ? 1 : 0;
	}
	return psvr ? 2 : (psvr_box ? 1 : 0);
}

#ifdef __cplusplus
}
#endif
