// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

struct psvr2_function_button_gesture
{
	int64_t last_press_ns;
	uint64_t toggle_count;
};

//! Call on a rising edge from a timestamped status report.
static inline void
psvr2_function_button_press(struct psvr2_function_button_gesture *gesture, int64_t now_ns)
{
	const int64_t debounce_ns = 40000000;
	const int64_t double_press_ns = 450000000;
	if (gesture->last_press_ns != 0) {
		const int64_t elapsed_ns = now_ns - gesture->last_press_ns;
		if (elapsed_ns < debounce_ns) {
			return;
		}
		if (elapsed_ns <= double_press_ns) {
			gesture->toggle_count++;
			gesture->last_press_ns = 0;
			return;
		}
	}
	gesture->last_press_ns = now_ns;
}
