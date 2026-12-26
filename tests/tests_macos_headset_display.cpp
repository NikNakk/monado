// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#include "catch_amalgamated.hpp"
#include "../src/xrt/compositor/main/comp_macos_headset_display.h"

#include <cstdio>

static const comp_macos_display_id psvr2 = {"PS VR2", COMP_MACOS_EDID_VENDOR_SONY, 0x1234, 4000};
static const comp_macos_display_id psvr2_unnamed = {"Display", 0, 0, 4000};
static const comp_macos_display_id psvr = {"SIE  HMD *08", COMP_MACOS_EDID_VENDOR_SONY, 0x0704, 1920};
static const comp_macos_display_id psvr_box = {"TV", COMP_MACOS_EDID_VENDOR_SONY, 0xB403, 1920};
static const comp_macos_display_id sony_tv = {"SONY TV", COMP_MACOS_EDID_VENDOR_SONY, 0x0101, 1920};
static const comp_macos_display_id other_vendor = {"Monitor", 0x10AC, 0x0704, 1920};

TEST_CASE("PSVR uses its own display, then its processor unit's, and never another")
{
	const auto rank = [](const comp_macos_display_id &d) {
		return comp_macos_headset_display_rank(COMP_MACOS_HEADSET_PSVR, &d);
	};
	CHECK(rank(psvr) > rank(psvr_box));
	CHECK(rank(psvr_box) > 0);
	CHECK(rank(psvr2) == 0);
	CHECK(rank(psvr2_unnamed) == 0);
	CHECK(rank(sony_tv) == 0);
	CHECK(rank(other_vendor) == 0);
}

TEST_CASE("PS VR2 uses its name, then its width, and never a PSVR")
{
	const auto rank = [](const comp_macos_display_id &d) {
		return comp_macos_headset_display_rank(COMP_MACOS_HEADSET_PSVR2, &d);
	};
	CHECK(rank(psvr2) > rank(psvr2_unnamed));
	CHECK(rank(psvr2_unnamed) > 0);
	CHECK(rank(psvr) == 0);
	CHECK(rank(psvr_box) == 0);
	CHECK(rank(sony_tv) == 0);
}

TEST_CASE("Other head devices prefer a PS VR2, accept a PSVR and leave the TV picture alone")
{
	const auto rank = [](const comp_macos_display_id &d) {
		return comp_macos_headset_display_rank(COMP_MACOS_HEADSET_OTHER, &d);
	};
	CHECK(rank(psvr2) > rank(psvr2_unnamed));
	CHECK(rank(psvr2_unnamed) > rank(psvr));
	CHECK(rank(psvr) > 0);
	CHECK(rank(psvr_box) == 0);
	CHECK(rank(sony_tv) == 0);
}

TEST_CASE("The head device decides which headset it is")
{
	xrt_device xdev{};
	CHECK(comp_macos_headset_from_xdev(nullptr) == COMP_MACOS_HEADSET_OTHER);
	xdev.name = XRT_DEVICE_GENERIC_HMD;
	CHECK(comp_macos_headset_from_xdev(&xdev) == COMP_MACOS_HEADSET_OTHER);
	snprintf(xdev.str, sizeof(xdev.str), "PS VR Headset");
	CHECK(comp_macos_headset_from_xdev(&xdev) == COMP_MACOS_HEADSET_PSVR);
	xdev.name = XRT_DEVICE_PSVR2;
	CHECK(comp_macos_headset_from_xdev(&xdev) == COMP_MACOS_HEADSET_PSVR2);
}
