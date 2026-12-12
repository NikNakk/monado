// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#include "catch_amalgamated.hpp"
#include "util/u_play_area_reloc.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

TEST_CASE("4-DoF play-area relocalization recovers translation and yaw despite outliers")
{
	const float true_tx = 0.73f;
	const float true_ty = -0.18f;
	const float true_tz = -1.24f;
	const float true_yaw = 0.82f; // ~47 deg
	const float cy = std::cos(true_yaw);
	const float sy = std::sin(true_yaw);

	std::vector<struct xrt_vec3> saved;
	std::vector<struct xrt_vec3> curr;
	for (int i = 0; i < 24; ++i) {
		const float angle = static_cast<float>(i) * 0.26f;
		const float r = 1.2f + 0.35f * static_cast<float>(i % 4);
		struct xrt_vec3 s = {r * std::cos(angle), -0.8f + 0.1f * static_cast<float>(i % 7), r * std::sin(angle)};
		struct xrt_vec3 c = {cy * s.x + sy * s.z + true_tx, s.y + true_ty, -sy * s.x + cy * s.z + true_tz};
		if (i % 5 == 0) {
			// Inject 20% gross outliers.
			c.x += 2.5f;
			c.z -= 1.8f;
		}
		saved.push_back(s);
		curr.push_back(c);
	}

	struct u_play_area_reloc_transform xf = {};
	REQUIRE(u_play_area_reloc_solve_4dof(saved.data(), curr.data(), saved.size(), 0.05f, &xf));
	CHECK(xf.inliers >= 18);
	CHECK(xf.rmse_m < 0.005f);
	CHECK(xf.tx == Catch::Approx(true_tx).margin(1e-3f));
	CHECK(xf.ty == Catch::Approx(true_ty).margin(1e-3f));
	CHECK(xf.tz == Catch::Approx(true_tz).margin(1e-3f));
	CHECK(xf.yaw == Catch::Approx(true_yaw).margin(1e-3f));

	struct u_play_area_polygon poly = {};
	poly.count = 4;
	poly.floor_y = -1.5f;
	poly.points[0] = {-1.0f, -1.0f};
	poly.points[1] = {1.0f, -1.0f};
	poly.points[2] = {1.0f, 1.0f};
	poly.points[3] = {-1.0f, 1.0f};

	struct u_play_area_polygon aligned = {};
	u_play_area_reloc_transform_polygon(&poly, &xf, &aligned);
	CHECK(u_play_area_valid(&aligned));
	CHECK(aligned.floor_y == Catch::Approx(-1.5f + true_ty).margin(1e-3f));
	CHECK(aligned.points[0].x == Catch::Approx(cy * -1.0f + sy * -1.0f + true_tx).margin(1e-3f));
	CHECK(aligned.points[0].y == Catch::Approx(-sy * -1.0f + cy * -1.0f + true_tz).margin(1e-3f));
}

TEST_CASE("play-area visual anchors round-trip through binary file")
{
	const char *path = "/tmp/test-play-area-anchors-v1.bin";
	struct u_play_area_reloc_anchor anchors[12] = {};
	for (int i = 0; i < 12; ++i) {
		anchors[i].x = 0.5f * static_cast<float>(i);
		anchors[i].y = -0.25f * static_cast<float>(i);
		anchors[i].z = 1.25f * static_cast<float>(i);
		std::memset(anchors[i].desc, i + 1, sizeof(anchors[i].desc));
	}
	REQUIRE(u_play_area_reloc_save_anchors(path, anchors, 12));

	struct u_play_area_reloc_anchor loaded[16] = {};
	size_t count = 0;
	REQUIRE(u_play_area_reloc_load_anchors(path, loaded, 16, &count));
	REQUIRE(count == 12);
	CHECK(loaded[7].x == Catch::Approx(anchors[7].x));
	CHECK(loaded[7].y == Catch::Approx(anchors[7].y));
	CHECK(loaded[7].z == Catch::Approx(anchors[7].z));
	CHECK(std::memcmp(loaded[7].desc, anchors[7].desc, 32) == 0);
	std::remove(path);
}
