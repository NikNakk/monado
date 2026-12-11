// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#include "../src/xrt/compositor/main/comp_macos_presenter.h"
#include "../src/xrt/drivers/psvr2/psvr2_function_button.h"
#include "util/u_play_area.h"
#include "catch_amalgamated.hpp"
#include <cstdlib>
#include <string>

TEST_CASE("PS VR2 passthrough requires a deliberate double press", "[macos][presenter]")
{
	constexpr int64_t ms = 1000000;
	psvr2_function_button_gesture button{};
	psvr2_function_button_press(&button, 100 * ms);
	psvr2_function_button_press(&button, 109 * ms);
	CHECK(button.toggle_count == 0);
	psvr2_function_button_press(&button, 300 * ms);
	CHECK(button.toggle_count == 1);
	psvr2_function_button_press(&button, 500 * ms);
	psvr2_function_button_press(&button, 1000 * ms);
	CHECK(button.toggle_count == 1);
	psvr2_function_button_press(&button, 1450 * ms);
	CHECK(button.toggle_count == 2);
}

TEST_CASE("macOS presenter selection is explicit and defaults to WSI", "[macos][presenter]")
{
	comp_macos_presenter mode = COMP_MACOS_PRESENTER_WSI_ADAPTIVE;
	CHECK(comp_macos_presenter_parse(nullptr, &mode));
	CHECK(mode == COMP_MACOS_PRESENTER_WSI);
	CHECK(comp_macos_presenter_parse("native", &mode));
	CHECK(mode == COMP_MACOS_PRESENTER_NATIVE);
	CHECK(comp_macos_presenter_parse("wsi", &mode));
	CHECK(mode == COMP_MACOS_PRESENTER_WSI);
	CHECK(comp_macos_presenter_parse("wsi-adaptive", &mode));
	CHECK(mode == COMP_MACOS_PRESENTER_WSI_ADAPTIVE);
	for (auto value : {"", "WSI", "wsi ", "adaptive", "wsi-generic", "0", "1"}) {
		mode = COMP_MACOS_PRESENTER_NATIVE;
		CAPTURE(value);
		CHECK_FALSE(comp_macos_presenter_parse(value, &mode));
		CHECK(mode == COMP_MACOS_PRESENTER_WSI);
	}
}

#ifdef __APPLE__
TEST_CASE("macOS presenter runtime reads the selector once", "[macos][presenter-runtime]")
{
	const char *value = std::getenv("XRT_MACOS_PRESENTER");
	std::string saved = value ? value : "";
	bool was_set = value != nullptr;
	comp_macos_presenter expected;
	(void)comp_macos_presenter_parse(value, &expected);
	CHECK(comp_macos_presenter_get() == expected);
	CHECK(comp_macos_presenter_is_wsi() == (expected != COMP_MACOS_PRESENTER_NATIVE));
	setenv("XRT_MACOS_PRESENTER", expected == COMP_MACOS_PRESENTER_NATIVE ? "wsi" : "native", 1);
	CHECK(comp_macos_presenter_get() == expected);
	if (was_set)
		setenv("XRT_MACOS_PRESENTER", saved.c_str(), 1);
	else
		unsetenv("XRT_MACOS_PRESENTER");
}
#endif


TEST_CASE("The room perimeter supports concave outlines and rejects crossings", "[macos][play-area]")
{
	u_play_area_polygon outline{};
	outline.count = 6;
	outline.points[0] = {0, 0};
	outline.points[1] = {3, 0};
	outline.points[2] = {3, 1};
	outline.points[3] = {1, 1};
	outline.points[4] = {1, 3};
	outline.points[5] = {0, 3};
	CHECK(u_play_area_valid(&outline));
	CHECK(u_play_area_distance(&outline, {0.5f, 0.5f}) == 0.5f);
	CHECK(u_play_area_distance(&outline, {2, 2}) == -1.0f);
	CHECK(u_play_area_distance(&outline, {1, 2}) == 0.0f);
	std::swap(outline.points[1], outline.points[4]);
	CHECK_FALSE(u_play_area_valid(&outline));
	outline.points[1] = outline.points[0];
	CHECK_FALSE(u_play_area_valid(&outline));
}
