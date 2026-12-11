// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "psvr2_eye_fit_client.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <optional>

struct lens_fit_sample
{
	float yaw = 0;
	float pitch = 0;
	eye_fit_reading fit{};
};

struct lens_fit_target
{
	float yaw;
	float pitch;
};

constexpr std::array<lens_fit_target, 5> k_lens_fit_targets = {{{0, 0}, {-15, 0}, {15, 0}, {0, -12}, {0, 12}}};

// Convert gaze into fractions of the measured horizontal and vertical sweeps.
// Keep the two axes independent even when the actual samples are slightly oblique.
struct lens_fit_compensation
{
	lens_fit_sample centre{};
	std::array<float, 2> horizontal_x{}, horizontal_y{}, vertical_x{}, vertical_y{};
	float yaw_h = 0, pitch_h = 0, yaw_v = 0, pitch_v = 0, determinant = 0;

	std::array<float, 2>
	fractions(float yaw, float pitch) const
	{
		yaw -= centre.yaw;
		pitch -= centre.pitch;
		return {(pitch_v * yaw - yaw_v * pitch) / determinant, (yaw_h * pitch - pitch_h * yaw) / determinant};
	}

	eye_fit_reading
	adjust(lens_fit_sample sample) const
	{
		const auto [h, v] = fractions(sample.yaw, sample.pitch);
		for (size_t eye = 0; eye < 2; ++eye) {
			sample.fit.x_mm[eye] -= h * horizontal_x[eye] + v * vertical_x[eye];
			sample.fit.y_mm[eye] -= h * horizontal_y[eye] + v * vertical_y[eye];
		}
		return sample.fit;
	}

	bool
	covers(float yaw, float pitch) const
	{
		const auto [h, v] = fractions(yaw, pitch);
		return std::abs(h) + std::abs(v) <= 0.55f;
	}
};

inline std::optional<lens_fit_compensation>
fit_lens_gaze(const std::array<lens_fit_sample, 5> &samples)
{
	const auto &[centre, left, right, down, up] = samples;
	lens_fit_compensation fit;
	fit.centre = centre;
	fit.yaw_h = right.yaw - left.yaw;
	fit.pitch_h = right.pitch - left.pitch;
	fit.yaw_v = up.yaw - down.yaw;
	fit.pitch_v = up.pitch - down.pitch;
	fit.determinant = fit.yaw_h * fit.pitch_v - fit.pitch_h * fit.yaw_v;
	if (fit.determinant < 75 || fit.yaw_h < 10 || fit.pitch_v < 8 ||
	    !(left.yaw < centre.yaw - 4 && right.yaw > centre.yaw + 4 && down.pitch < centre.pitch - 3 &&
	      up.pitch > centre.pitch + 3)) {
		return std::nullopt;
	}
	for (size_t i = 0; i < 2; ++i) {
		fit.horizontal_x[i] = right.fit.x_mm[i] - left.fit.x_mm[i];
		fit.horizontal_y[i] = right.fit.y_mm[i] - left.fit.y_mm[i];
		fit.vertical_x[i] = up.fit.x_mm[i] - down.fit.x_mm[i];
		fit.vertical_y[i] = up.fit.y_mm[i] - down.fit.y_mm[i];
	}
	for (const auto &sample : samples) {
		if (sample.fit.valid_eyes != 3 ||
		    std::abs(sample.fit.lens_spacing_mm - centre.fit.lens_spacing_mm) > 0.4f) {
			return std::nullopt;
		}
		const auto corrected = fit.adjust(sample);
		for (size_t eye = 0; eye < 2; ++eye) {
			if (std::hypot(corrected.x_mm[eye] - centre.fit.x_mm[eye],
			               corrected.y_mm[eye] - centre.fit.y_mm[eye]) > 1.5f) {
				return std::nullopt;
			}
		}
	}
	return fit;
}
