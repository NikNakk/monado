// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0

#include "util/u_sense_cal_control.h"
#include "xrt/xrt_config_os.h"
#include "util/u_file.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef XRT_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define SENSE_CAL_MAX_FRAMES 300

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_file = NULL;
static bool g_active = false;
static bool g_env_checked = false;
static uint32_t g_frames = 0;
static uint32_t g_cam_obs[4] = {0};

bool
u_sense_cal_default_path(char *out_path, size_t out_size)
{
	if (out_path == NULL || out_size == 0) {
		return false;
	}
	const char *env_path = getenv("PSVR2_SENSE_CAL_DUMP");
	int n = (env_path != NULL && env_path[0] != '\0')
	            ? snprintf(out_path, out_size, "%s", env_path)
	            : u_file_get_path_in_config_dir("psvr2/sense-cal-observations.jsonl", out_path, out_size);
	return n > 0 && (size_t)n < out_size;
}

static bool
open_dump_file_locked(const char *path)
{
#ifdef XRT_OS_UNIX
	if (getenv("PSVR2_SENSE_CAL_DUMP") == NULL) {
		char dir[4096];
		int n = u_file_get_config_dir(dir, sizeof(dir));
		if (n > 0 && (size_t)n < sizeof(dir)) {
			(void)mkdir(dir, 0700);
			char sub[4096];
			int m = snprintf(sub, sizeof(sub), "%s/psvr2", dir);
			if (m > 0 && (size_t)m < sizeof(sub)) {
				(void)mkdir(sub, 0700);
			}
		}
	}
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		return false;
	}
	g_file = fdopen(fd, "w");
	if (g_file == NULL) {
		close(fd);
		return false;
	}
	return true;
#else
	g_file = fopen(path, "w");
	return g_file != NULL;
#endif
}

static void
maybe_init_from_env_locked(void)
{
	if (g_env_checked) {
		return;
	}
	g_env_checked = true;
	const char *env_path = getenv("PSVR2_SENSE_CAL_DUMP");
	if (env_path != NULL && env_path[0] != '\0' && open_dump_file_locked(env_path)) {
		g_active = true;
	}
}

bool
u_sense_cal_control(enum u_sense_cal_action action, struct u_sense_cal_status *out_status)
{
	pthread_mutex_lock(&g_lock);
	maybe_init_from_env_locked();
	bool ok = true;
	if (action == U_SENSE_CAL_START) {
		if (g_file != NULL) {
			fclose(g_file);
			g_file = NULL;
		}
		g_active = false;
		g_frames = 0;
		memset(g_cam_obs, 0, sizeof(g_cam_obs));
		char path[4096];
		if (u_sense_cal_default_path(path, sizeof(path)) && open_dump_file_locked(path)) {
			g_active = true;
		} else {
			ok = false;
		}
	} else if (action == U_SENSE_CAL_STOP) {
		if (g_file != NULL) {
			fflush(g_file);
			fclose(g_file);
			g_file = NULL;
		}
		g_active = false;
	}
	if (out_status != NULL) {
		out_status->active = g_active;
		out_status->frames = g_frames;
		for (int i = 0; i < 4; ++i) {
			out_status->cam_obs[i] = g_cam_obs[i];
		}
	}
	pthread_mutex_unlock(&g_lock);
	return ok;
}

bool
u_sense_cal_is_active(void)
{
	pthread_mutex_lock(&g_lock);
	maybe_init_from_env_locked();
	const bool active = g_active && g_file != NULL && g_frames < SENSE_CAL_MAX_FRAMES;
	pthread_mutex_unlock(&g_lock);
	return active;
}

void
u_sense_cal_write_line(const char *line, size_t len, const uint32_t cam_obs_delta[4])
{
	if (line == NULL || len == 0) {
		return;
	}
	pthread_mutex_lock(&g_lock);
	if (g_active && g_file != NULL && g_frames < SENSE_CAL_MAX_FRAMES) {
		if (fwrite(line, 1, len, g_file) == len) {
			fflush(g_file);
			g_frames++;
			for (int i = 0; i < 4; ++i) {
				g_cam_obs[i] += cam_obs_delta[i];
			}
			if (g_frames >= SENSE_CAL_MAX_FRAMES) {
				fclose(g_file);
				g_file = NULL;
				g_active = false;
			}
		}
	}
	pthread_mutex_unlock(&g_lock);
}
