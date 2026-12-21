// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct eye_fit_client;

struct eye_fit_reading
{
	float x_mm[2];
	float y_mm[2];
	float lens_spacing_mm;
	uint32_t valid_eyes;
	bool available;
};

struct eye_fit_client *
eye_fit_client_open(void);

bool
eye_fit_client_read(struct eye_fit_client *client, struct eye_fit_reading *out);

void
eye_fit_client_close(struct eye_fit_client *client);

#ifdef __cplusplus
}
#endif
