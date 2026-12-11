// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum u_sense_cal_action
{
	U_SENSE_CAL_STATUS = 0,
	U_SENSE_CAL_START = 1,
	U_SENSE_CAL_STOP = 2,
};

struct u_sense_cal_status
{
	bool active;
	uint32_t frames;
	uint32_t cam_obs[4];
};

//! Default private path for Sense self-calibration observations (`<config_dir>/psvr2/sense-cal-observations.jsonl`).
bool
u_sense_cal_default_path(char *out_path, size_t out_size);

//! Start, stop, or query the process-local Sense calibration observation dump.
bool
u_sense_cal_control(enum u_sense_cal_action action, struct u_sense_cal_status *out_status);

//! Record one JSONL observation line if active (called by the constellation tracker worker).
bool
u_sense_cal_is_active(void);

void
u_sense_cal_write_line(const char *line, size_t len, const uint32_t cam_obs_delta[4]);

#ifdef __cplusplus
}
#endif
