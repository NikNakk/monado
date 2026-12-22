// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: LGPL-2.1-or-later
#include "foveation/u_foveation_angular.h"
#include "catch_amalgamated.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
TEST_CASE("Angular gaze preserves quantization, hysteresis, hold and fallback", "[foveation][angular]")
{
	u_foveation_angular_config c = {.3f, 12.f, 27.f, 2.f, true, U_FOVEATION_ANGULAR_SMOOTHSTEP, 0};
	u_foveation_angular_history h = {};
	REQUIRE(u_foveation_angular_config_valid(&c));
	u_foveation_angular_update(&c, true, 10.1f, -4.1f, &h);
	REQUIRE(h.have_gaze);
	REQUIRE(h.yaw == 10);
	REQUIRE(h.pitch == -4);
	u_foveation_angular_update(&c, true, 11.f, -4.f, &h);
	REQUIRE(h.yaw == 10);
	u_foveation_angular_update(&c, true, 11.3f, -4.f, &h);
	REQUIRE(h.yaw == 12);
	for (unsigned i = 0; i < 30; ++i) {
		u_foveation_angular_update(&c, false, 0, 0, &h);
		REQUIRE(h.have_gaze);
	}
	u_foveation_angular_update(&c, false, 0, 0, &h);
	REQUIRE_FALSE(h.have_gaze);
	u_foveation_angular_update(&c, true, 60, -60, &h);
	REQUIRE(h.yaw == 45);
	REQUIRE(h.pitch == -45);
	u_foveation_angular_update(&c, true, NAN, NAN, &h);
	REQUIRE(h.invalid_calls == 1);
	c.eye_tracked = false;
	h = {};
	u_foveation_angular_update(&c, true, 10, 10, &h);
	REQUIRE_FALSE(h.have_gaze);
}
TEST_CASE("Angular profiles are unsupported without threshold-foveation", "[foveation][angular]")
{
	if (u_foveation_angular_available())
		return;
	u_foveation_angular_target t = {
	    1024, 512, {{0, 0, 512, 512, -.9f, .8f, .85f, -.8f}, {512, 0, 512, 512, -.8f, .9f, .85f, -.8f}}};
	u_foveation_angular_config c = {.3f, 12, 27, 2, true, U_FOVEATION_ANGULAR_SMOOTHSTEP, 0};
	u_foveation_angular_history h = {};
	u_foveation_angular_recipe r = {};
	REQUIRE(u_foveation_angular_config_valid(&c)); // policy validation is Monado's own
	REQUIRE_FALSE(u_foveation_angular_target_valid(&t));
	REQUIRE_FALSE(u_foveation_angular_build_recipe(&c, &t, &h, &r));
}

TEST_CASE("Angular targets reject invalid geometry and FOVs", "[foveation][angular]")
{
	if (!u_foveation_angular_available())
		return;
	u_foveation_angular_target t = {
	    1024, 512, {{0, 0, 512, 512, -.9f, .8f, .85f, -.8f}, {512, 0, 512, 512, -.8f, .9f, .85f, -.8f}}};
	REQUIRE(u_foveation_angular_target_valid(&t));
	t.views[1].x = INT32_MAX;
	REQUIRE_FALSE(u_foveation_angular_target_valid(&t));
	t.views[1].x = 512;
	t.views[0].up = NAN;
	REQUIRE_FALSE(u_foveation_angular_target_valid(&t));
	t.views[0].up = 1.58f;
	REQUIRE_FALSE(u_foveation_angular_target_valid(&t));
	u_foveation_angular_config c = {.3f, 12, 27, 2, true, U_FOVEATION_ANGULAR_SMOOTHSTEP, 0};
	c.outer = NAN;
	REQUIRE_FALSE(u_foveation_angular_config_valid(&c));
	c.outer = .3f;
	c.step = 0;
	REQUIRE_FALSE(u_foveation_angular_config_valid(&c));
}

TEST_CASE("Gaussian alternatives preserve linear-rate bounds and separable identity", "[foveation][angular]")
{
	if (!u_foveation_angular_available())
		return;
	struct u_foveation_angular_config c = {.3f, 12, 27, 2, true, U_FOVEATION_ANGULAR_GAUSSIAN_CLAMPED, 15};
	REQUIRE(u_foveation_angular_config_valid(&c));
	for (int shape = 1; shape <= 3; ++shape) {
		c.shape = (enum u_foveation_angular_shape)shape;
		float last = 1;
		for (unsigned angle = 0; angle <= 90; ++angle) {
			float a = u_foveation_angular_axis_rate(&c, float(angle), 20, 35);
			REQUIRE(a >= .3f);
			REQUIRE(a <= 1);
			REQUIRE(a <= last);
			REQUIRE(a == u_foveation_angular_axis_rate(&c, -float(angle), 20, 35));
			last = a;
		}
		REQUIRE(u_foveation_angular_axis_rate(&c, 0, 20, 35) == 1);
	}
	c.shape = U_FOVEATION_ANGULAR_GAUSSIAN_CLAMPED;
	float x = u_foveation_angular_axis_rate(&c, 8, 20, 35), y = u_foveation_angular_axis_rate(&c, 12, 20, 35);
	REQUIRE(x * y == Catch::Approx(std::exp(-.5f * (8 * 8 + 12 * 12) / (15 * 15))));
	c.shape = U_FOVEATION_ANGULAR_GAUSSIAN_CORE;
	REQUIRE(u_foveation_angular_axis_rate(&c, 20, 20, 35) == 1);
	REQUIRE(u_foveation_angular_axis_rate(&c, 21, 20, 35) < 1);
	c.sigma_degrees = 0;
	REQUIRE_FALSE(u_foveation_angular_config_valid(&c));
	c.sigma_degrees = NAN;
	REQUIRE_FALSE(u_foveation_angular_config_valid(&c));
	c.sigma_degrees = 181;
	REQUIRE_FALSE(u_foveation_angular_config_valid(&c));
	c.shape = (enum u_foveation_angular_shape)99;
	REQUIRE_FALSE(u_foveation_angular_config_valid(&c));
	c.shape = U_FOVEATION_ANGULAR_SMOOTHSTEP;
	c.sigma_degrees = 0;
	REQUIRE(u_foveation_angular_config_valid(&c));
}

TEST_CASE("Tracked alternatives preserve the broad legacy loss fallback", "[foveation][angular]")
{
	if (!u_foveation_angular_available())
		return;
	struct u_foveation_angular_target t = {
	    1024, 512, {{0, 0, 512, 512, -.9f, .8f, .85f, -.8f}, {512, 0, 512, 512, -.8f, .9f, .85f, -.8f}}};
	struct u_foveation_angular_config c = {.3f, 12, 27, 2, true, U_FOVEATION_ANGULAR_SMOOTHSTEP, 20};
	struct u_foveation_angular_history h = {};
	struct u_foveation_angular_recipe legacy = {}, alternative = {};
	u_foveation_angular_build_recipe(&c, &t, &h, &legacy);
	for (int shape = 1; shape <= 3; ++shape) {
		c.shape = (enum u_foveation_angular_shape)shape;
		u_foveation_angular_build_recipe(&c, &t, &h, &alternative);
		REQUIRE(std::memcmp(&legacy, &alternative, sizeof(legacy)) == 0);
		c.eye_tracked = false;
		u_foveation_angular_build_recipe(&c, &t, &h, &alternative);
		REQUIRE(std::memcmp(&legacy, &alternative, sizeof(legacy)) != 0);
		c.eye_tracked = true;
	}
}

TEST_CASE("Swapped vertical angles mirror the map within each view", "[foveation][angular]")
{
	if (!u_foveation_angular_available())
		return;
	const u_foveation_angular_config c = {.3f, 12, 27, 2, true, U_FOVEATION_ANGULAR_SMOOTHSTEP, 0};
	u_foveation_angular_history h = {};
	u_foveation_angular_update(&c, true, 10.f, 14.f, &h);
	// Rows are 16 pixels. The angles are asymmetric, so a mirrored gaze alone would not match.
	const u_foveation_angular_view up = {0, 0, 512, 512, -.9f, .8f, .85f, -.7f};
	u_foveation_angular_view down = up;
	std::swap(down.up, down.down);
	u_foveation_angular_recipe a = {}, b = {};

	SECTION("gaze angles do not depend on how the image is stored")
	{
		float yaw[2], pitch[2];
		u_foveation_angular_angles(&up, .2f, .4f, &yaw[0], &pitch[0]);
		u_foveation_angular_angles(&down, .2f, .4f, &yaw[1], &pitch[1]);
		CHECK(yaw[0] == yaw[1]);
		CHECK(pitch[0] == pitch[1]);
	}
	SECTION("views filling the target")
	{
		const u_foveation_angular_target upright = {512, 512, {up, up}}, flipped = {512, 512, {down, down}};
		REQUIRE(u_foveation_angular_target_valid(&flipped));
		REQUIRE(u_foveation_angular_build_recipe(&c, &upright, &h, &a));
		REQUIRE(u_foveation_angular_build_recipe(&c, &flipped, &h, &b));
		CHECK(std::memcmp(a.horizontal, b.horizontal, sizeof(a.horizontal)) == 0);
		CHECK(std::memcmp(a.vertical, b.vertical, sizeof(a.vertical)) != 0);
		for (unsigned i = 0; i < 32; ++i)
			CHECK(a.vertical[i] == b.vertical[31 - i]);
	}
	SECTION("a view covering part of the target stays in its rectangle")
	{
		u_foveation_angular_view part = up, part_down = down;
		part.height = part_down.height = 256;
		part.y = part_down.y = 64;
		const u_foveation_angular_target upright = {512, 512, {part, part}};
		const u_foveation_angular_target flipped = {512, 512, {part_down, part_down}};
		REQUIRE(u_foveation_angular_build_recipe(&c, &upright, &h, &a));
		REQUIRE(u_foveation_angular_build_recipe(&c, &flipped, &h, &b));
		for (unsigned i = 0; i < 32; ++i) {
			const bool inside = i >= 4 && i < 20;
			CHECK(b.vertical[i] == (inside ? a.vertical[23 - i] : .3f));
		}
	}
	SECTION("one view of each kind keeps the higher rate")
	{
		const u_foveation_angular_target upright = {512, 512, {up, up}}, mixed = {512, 512, {up, down}};
		REQUIRE(u_foveation_angular_build_recipe(&c, &upright, &h, &a));
		REQUIRE(u_foveation_angular_build_recipe(&c, &mixed, &h, &b));
		CHECK(std::memcmp(a.horizontal, b.horizontal, sizeof(a.horizontal)) == 0);
		for (unsigned i = 0; i < 32; ++i)
			CHECK(b.vertical[i] == std::max(a.vertical[i], a.vertical[31 - i]));
	}
	SECTION("equal angles are still rejected")
	{
		u_foveation_angular_view flat = up;
		flat.down = flat.up;
		const u_foveation_angular_target t = {512, 512, {flat, flat}};
		CHECK_FALSE(u_foveation_angular_target_valid(&t));
	}
}
