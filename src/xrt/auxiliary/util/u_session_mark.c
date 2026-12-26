// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief One-shot frame capture requests for session marks.
 * @ingroup aux_util
 */

#include "util/u_session_mark.h"

#include <pthread.h>
#include <stdio.h>
#ifdef __APPLE__
#include <stdlib.h>
#include <unistd.h>
#endif
#include <string.h>
#include <time.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_path[1024];
static bool g_pending = false;

void
u_session_mark_request_capture(const char *path)
{
	pthread_mutex_lock(&g_lock);
	snprintf(g_path, sizeof(g_path), "%s", path);
	g_pending = true;
	pthread_mutex_unlock(&g_lock);
}

bool
u_session_mark_capture_pending(void)
{
	pthread_mutex_lock(&g_lock);
	bool pending = g_pending;
	pthread_mutex_unlock(&g_lock);
	return pending;
}

bool
u_session_mark_take_capture(char *out_path, size_t out_size)
{
	pthread_mutex_lock(&g_lock);
	bool pending = g_pending;
	if (pending) {
		snprintf(out_path, out_size, "%s", g_path);
		g_pending = false;
	}
	pthread_mutex_unlock(&g_lock);
	return pending;
}

static pthread_mutex_t g_tick_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_tick_cond = PTHREAD_COND_INITIALIZER;
static uint64_t g_tick = 0;

void
u_session_mark_frame_tick(void)
{
	pthread_mutex_lock(&g_tick_lock);
	g_tick++;
	pthread_cond_broadcast(&g_tick_cond);
	pthread_mutex_unlock(&g_tick_lock);
}

bool
u_session_mark_wait_frame(int64_t timeout_ns)
{
	// pthread_cond_timedwait takes an absolute CLOCK_REALTIME deadline.
	struct timespec deadline;
#ifdef _WIN32
	timespec_get(&deadline, TIME_UTC);
#else
	clock_gettime(CLOCK_REALTIME, &deadline);
#endif
	int64_t ns = deadline.tv_nsec + timeout_ns;
	deadline.tv_sec += ns / 1000000000;
	deadline.tv_nsec = ns % 1000000000;

	pthread_mutex_lock(&g_tick_lock);
	uint64_t seen = g_tick;
	int ret = 0;
	while (g_tick == seen && ret == 0) {
		ret = pthread_cond_timedwait(&g_tick_cond, &g_tick_lock, &deadline);
	}
	bool ticked = g_tick != seen;
	pthread_mutex_unlock(&g_tick_lock);
	return ticked;
}

// The service owns one remote hub. Freeze the cursor while the two eyes
// are read back. Count application submissions, not compositor refreshes.
static uint32_t *app_cursor;
static uint32_t app_count;
static uint32_t hold;
static const char *output_dir;
#ifdef __APPLE__
static const char *ready_path;
#endif
static unsigned checkpoint;
static bool capturing;
static uint64_t submissions;

void
u_session_replay_attach(uint32_t *cursor, uint32_t count, const char *dir, uint32_t warmup)
{
	pthread_mutex_lock(&g_lock);
	app_cursor = cursor;
	app_count = count;
	hold = warmup;
	output_dir = dir;
#ifdef __APPLE__
	ready_path = cursor ? getenv("REMOTE_REPLAY_READY") : NULL;
#endif
	checkpoint = 0;
	submissions = 0;
	capturing = false;
	pthread_mutex_unlock(&g_lock);
}

void
u_session_replay_commit(void)
{
#ifdef __APPLE__
	pthread_mutex_lock(&g_lock);
	if (!app_cursor || checkpoint >= 3 || capturing) {
		pthread_mutex_unlock(&g_lock);
		return;
	}
	// A game may submit its intro and loading screens for an arbitrary duration.
	if (ready_path) {
		if (access(ready_path, F_OK) != 0) {
			pthread_mutex_unlock(&g_lock);
			return;
		}
		ready_path = NULL;
		fprintf(stderr, "Replay scene ready\n");
	}
	submissions++;
	uint32_t index = __atomic_load_n(app_cursor, __ATOMIC_ACQUIRE);
	uint32_t target = checkpoint == 0 ? 0 : checkpoint == 1 ? app_count / 2 : app_count - 1;
	if (index < target) {
		__atomic_store_n(app_cursor, index + 1, __ATOMIC_RELEASE);
	} else if (hold > 0) {
		hold--;
	} else {
		snprintf(g_path, sizeof(g_path), "%s/%u", output_dir, checkpoint);
		fprintf(stderr, "Replay checkpoint=%u sample=%u submissions=%llu\n", checkpoint, index,
		        (unsigned long long)submissions);
		g_pending = capturing = true;
	}
	pthread_mutex_unlock(&g_lock);
#endif
}

void
u_session_replay_captured(void)
{
	pthread_mutex_lock(&g_lock);
	if (capturing) {
		checkpoint++;
		hold = 5;
		capturing = false;
	}
	pthread_mutex_unlock(&g_lock);
}
