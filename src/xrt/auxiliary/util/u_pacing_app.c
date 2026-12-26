// Copyright 2020-2022, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Shared frame timing code.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup aux_util
 */

#include "os/os_time.h"

#include "util/u_var.h"
#include "util/u_time.h"
#include "util/u_misc.h"
#include "util/u_debug.h"
#include "util/u_timing_trace.h"
#include "util/u_pacing.h"
#include "util/u_metrics.h"
#include "util/u_logging.h"
#include "util/u_trace_marker.h"

#include <stdio.h>
#include <inttypes.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#ifdef XRT_OS_OSX
#include <unistd.h>
#endif

DEBUG_GET_ONCE_LOG_OPTION(log_level, "U_PACING_APP_LOG", U_LOGGING_WARN)
DEBUG_GET_ONCE_FLOAT_OPTION(min_app_time_ms, "U_PACING_APP_MIN_TIME_MS", 1.0f)
DEBUG_GET_ONCE_FLOAT_OPTION(min_margin_ms, "U_PACING_APP_MIN_MARGIN_MS", 2.0f)
DEBUG_GET_ONCE_BOOL_OPTION(use_min_frame_period, "U_PACING_APP_USE_MIN_FRAME_PERIOD", false)
DEBUG_GET_ONCE_BOOL_OPTION(immediate_wait_frame_return, "U_PACING_APP_IMMEDIATE_WAIT_FRAME_RETURN", false)
DEBUG_GET_ONCE_BOOL_OPTION(immediate_wait_frame_return_below_refresh,
                           "U_PACING_APP_IMMEDIATE_WAIT_FRAME_RETURN_BELOW_REFRESH",
                           false)
DEBUG_GET_ONCE_BOOL_OPTION(align_predicted_display_time_to_app_period,
                           "U_PACING_APP_ALIGN_PREDICTED_DISPLAY_TIME_TO_APP_PERIOD",
                           false)

#define UPA_LOG_T(...) U_LOG_IFL_T(debug_get_log_option_log_level(), __VA_ARGS__)
#define UPA_LOG_D(...) U_LOG_IFL_D(debug_get_log_option_log_level(), __VA_ARGS__)
#define UPA_LOG_I(...) U_LOG_IFL_I(debug_get_log_option_log_level(), __VA_ARGS__)
#define UPA_LOG_W(...) U_LOG_IFL_W(debug_get_log_option_log_level(), __VA_ARGS__)
#define UPA_LOG_E(...) U_LOG_IFL_E(debug_get_log_option_log_level(), __VA_ARGS__)

/*!
 * Define to validate latched and retired call. Currently disabled due to
 * simplistic frame allocation code, enable once improved.
 */
#undef VALIDATE_LATCHED_AND_RETIRED


/*
 *
 * Structs enums, and defines.
 *
 */

/*!
 * This controls how many frames are in the allocation array.
 *
 * @todo The allocation code is not good, this is a work around for index reuse
 *       causing asserts, change the code so we don't need it at all.
 */
#define FRAME_COUNT (128)

/*!
 * How much the total app time has to be above the display refresh period to cause an
 * immediate return from wait_frame if the immediate_wait_frame_return_below_refresh
 * option is enabled.
 */
#define IMMEDIATE_WAIT_FRAME_RETURN_MARGIN_NS U_TIME_HALF_MS_IN_NS

/*!
 * Adaptive margin (U_PACING_APP_ADAPTIVE_MARGIN; on by default on macOS,
 * where a headset replay kept the same delivery as a fixed margin with less
 * wake-to-display latency).
 *
 * A frame reaches the compositor in time when its GPU work finishes no later
 * than its predicted GPU-done time plus the margin, so the margin needed for a
 * given on-time rate is a quantile of recent overshoots (actual minus
 * predicted GPU-done time). The margin rises at once to cover a new quantile
 * and falls slowly, never below U_PACING_APP_MIN_MARGIN_MS or above
 * U_PACING_APP_MAX_MARGIN_MS.
 */
#define ADAPTIVE_WINDOW (360) // About four seconds at 90 Hz.
#define ADAPTIVE_MIN_SAMPLES (30)
#define ADAPTIVE_PAD_NS (U_TIME_1MS_IN_NS / 4)
#define ADAPTIVE_FALL_NS (U_TIME_1MS_IN_NS / 50) // Per completed frame.
#ifdef XRT_OS_OSX
#define ADAPTIVE_DEFAULT true
#else
#define ADAPTIVE_DEFAULT false
#endif

/*!
 * Automatic ASW half-rate lock (U_PACING_APP_ASW_MODE=auto).
 *
 * Halving the rate only helps an application that cannot keep up, so the lock
 * looks at what reached the display, not at how a frame compares with its own
 * running estimate: about half of all frames are slower than that estimate, and
 * CPU and GPU work overlap, so a frame can take longer than one period from wake
 * to GPU done and still hold the full rate.
 *
 * A frame is missed when its GPU work finished too late for the compositor to
 * show it at its predicted display time, or when display periods were skipped
 * since the previous frame. The lock engages when a quarter of the last
 * ASW_LOCK_WINDOW frames were missed, which is long enough to ignore a second or
 * so of stutter from loading. It releases when the busier of the CPU and the GPU
 * would have fitted in one period for at least half of the last ASW_UNLOCK_WINDOW
 * frames. Asking for more would trap an application that uses most of each period:
 * one that holds the full rate can still have a third of its frames take longer,
 * because the frames after them catch up.
 *
 * The release is therefore a trial. If the application starts missing again soon
 * after it, the next lock is held for twice as long, so that borderline scenes do
 * not keep changing rate.
 */
#define ASW_LOCK_WINDOW (240)   // About 2.7 seconds at 90 Hz.
#define ASW_UNLOCK_WINDOW (120) // The same time at half rate.
#define ASW_LOCK_MISSED (ASW_LOCK_WINDOW / 4)
#define ASW_UNLOCK_FITTING (ASW_UNLOCK_WINDOW / 2)
#define ASW_MIN_HOLD_NS (2 * (int64_t)U_TIME_1S_IN_NS)
#define ASW_MAX_HOLD_NS (64 * (int64_t)U_TIME_1S_IN_NS)
#define ASW_RELOCK_SOON_NS (10 * (int64_t)U_TIME_1S_IN_NS)

#ifdef XRT_OS_OSX
static FILE *g_macos_app_pacing_trace = NULL;
static bool g_macos_app_pacing_trace_failed = false;
static bool g_macos_app_pacing_trace_atexit_registered = false;
static uint64_t g_macos_app_pacing_trace_rows = 0;

static bool
macos_app_pacing_trace_enabled(void)
{
	return u_timing_trace_enabled();
}

static void
macos_app_pacing_trace_close(void)
{
	if (g_macos_app_pacing_trace == NULL) {
		return;
	}
	fflush(g_macos_app_pacing_trace);
	fclose(g_macos_app_pacing_trace);
	g_macos_app_pacing_trace = NULL;
}

static FILE *
macos_app_pacing_trace_get(void)
{
	if (!macos_app_pacing_trace_enabled() || g_macos_app_pacing_trace_failed) {
		return NULL;
	}
	if (g_macos_app_pacing_trace != NULL) {
		return g_macos_app_pacing_trace;
	}

	g_macos_app_pacing_trace = u_timing_trace_open("app_pacing", 64u * 1024u);
	if (g_macos_app_pacing_trace == NULL) {
		g_macos_app_pacing_trace_failed = true;
		return NULL;
	}
	fputs(
	    "event,session_id,client_frame_id,event_ns,wake_ns,predicted_display_ns,predicted_period_ns,display_time_"
	    "ns,"
	    "cpu_est_ns,draw_est_ns,gpu_est_ns,cpu_actual_ns,draw_actual_ns,gpu_actual_ns,margin_ns\n",
	    g_macos_app_pacing_trace);
	if (!g_macos_app_pacing_trace_atexit_registered) {
		atexit(macos_app_pacing_trace_close);
		g_macos_app_pacing_trace_atexit_registered = true;
	}
	return g_macos_app_pacing_trace;
}

static void
macos_app_pacing_trace_event(const char *event,
                             int64_t session_id,
                             int64_t frame_id,
                             int64_t event_ns,
                             int64_t wake_ns,
                             int64_t predicted_display_ns,
                             int64_t predicted_period_ns,
                             int64_t display_time_ns,
                             int64_t cpu_est_ns,
                             int64_t draw_est_ns,
                             int64_t gpu_est_ns,
                             int64_t cpu_actual_ns,
                             int64_t draw_actual_ns,
                             int64_t gpu_actual_ns,
                             int64_t margin_ns)
{
	FILE *file = macos_app_pacing_trace_get();
	if (file == NULL) {
		return;
	}
	flockfile(file);
	fprintf(file,
	        "%s,%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64
	        ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 "\n",
	        event, session_id, frame_id, event_ns, wake_ns, predicted_display_ns, predicted_period_ns,
	        display_time_ns, cpu_est_ns, draw_est_ns, gpu_est_ns, cpu_actual_ns, draw_actual_ns, gpu_actual_ns,
	        margin_ns);
	g_macos_app_pacing_trace_rows++;
	if (!u_timing_trace_fully_buffered() && (g_macos_app_pacing_trace_rows % 512 == 0)) {
		fflush(file);
	}
	funlockfile(file);
}
#else
// Only traced on macOS.
static inline void
macos_app_pacing_trace_event(const char *event,
                             int64_t session_id,
                             int64_t frame_id,
                             int64_t event_ns,
                             int64_t wake_ns,
                             int64_t predicted_display_ns,
                             int64_t predicted_period_ns,
                             int64_t display_time_ns,
                             int64_t cpu_est_ns,
                             int64_t draw_est_ns,
                             int64_t gpu_est_ns,
                             int64_t cpu_actual_ns,
                             int64_t draw_actual_ns,
                             int64_t gpu_actual_ns,
                             int64_t margin_ns)
{
	(void)margin_ns;
	(void)event;
	(void)session_id;
	(void)frame_id;
	(void)event_ns;
	(void)wake_ns;
	(void)predicted_display_ns;
	(void)predicted_period_ns;
	(void)display_time_ns;
	(void)cpu_est_ns;
	(void)draw_est_ns;
	(void)gpu_est_ns;
	(void)cpu_actual_ns;
	(void)draw_actual_ns;
	(void)gpu_actual_ns;
}
#endif

enum u_pa_state
{
	U_PA_READY,
	U_RT_WAIT_LEFT,
	U_RT_PREDICTED,
	U_RT_BEGUN,
	U_RT_DELIVERED,
	U_RT_GPU_DONE,
};

struct u_pa_frame
{
	int64_t frame_id;

	//! How long we thought the frame would take.
	int64_t predicted_frame_time_ns;

	//! When we predicted the app should wake up.
	int64_t predicted_wake_up_time_ns;

	//! When the client's GPU work should have completed.
	int64_t predicted_gpu_done_time_ns;

	//! When we predicted this frame to be shown.
	int64_t predicted_display_time_ns;

	//! The selected display period.
	int64_t predicted_display_period_ns;

	/*!
	 * When the app told us to display this frame, can be different
	 * then the predicted display time so we track that separately.
	 */
	int64_t display_time_ns;

	//! When something happened.
	struct
	{
		int64_t predicted_ns;
		int64_t wait_woke_ns;
		int64_t begin_ns;
		int64_t delivered_ns;
		int64_t gpu_done_ns;
	} when;

	enum u_pa_state state;
};

struct pacing_app
{
	struct u_pacing_app base;

	//! Id for this session.
	int64_t session_id;

	struct u_pa_frame frames[FRAME_COUNT];
	uint32_t current_frame;
	uint32_t next_frame;

	int64_t frame_counter;

	/*!
	 * Minimum calculated frame (total app time). Min app time lets you add
	 * of time between the time where the compositor picks the frame up and
	 * when the application is woken up. Essentially a minimum amount of
	 * latency between the app and the compositor (and by extension the
	 * display time).
	 *
	 * For applications that has varied frame times this lets the user tweak
	 * the values, trading latency for frame stability. Avoiding dropped
	 * frames, or jittery frame delivery.
	 *
	 * This does not effect frame cadence, you can essentially have 3x the
	 * frame periods time as latench but still run at frame cadence.
	 */
	struct u_var_draggable_f32 min_app_time_ms;

	/*!
	 * Minimum margin to use for calculating the app pacing. Currently this
	 * is the actual margin time used, but in the future we might calculate
	 * a margin time so this is called minimum to future proof.
	 */
	struct u_var_draggable_f32 min_margin_ms;

	struct
	{
		//! App time between wait returning and begin being called.
		int64_t cpu_time_ns;
		//! Time between begin and frame data being delivered.
		int64_t draw_time_ns;
		//! Time between the frame data being delivered and GPU completing.
		int64_t gpu_time_ns;
	} app; //!< App statistics.

	struct
	{
		//! The last display time that the thing driving this helper got.
		int64_t predicted_display_time_ns;
		//! The last display period the hardware is running at.
		int64_t predicted_display_period_ns;
		//! The extra time needed by the thing driving this helper.
		int64_t extra_ns;
	} last_input;

	int64_t last_returned_ns;

	//! Per-client policy; initialized from U_PACING_APP_USE_MIN_FRAME_PERIOD.
	bool use_min_frame_period;

	//! Opt-in adaptive margin, see ADAPTIVE_WINDOW.
	struct
	{
		bool enabled;
		double quantile;
		int64_t max_ns;
		int64_t margin_ns;
		int64_t overshoot_ns[ADAPTIVE_WINDOW];
		uint32_t count;
		uint32_t next;
	} adaptive;

	//! Opt-in ASW half-rate lock (U_PACING_APP_ASW_MODE=off|auto|force), see ASW_LOCK_WINDOW.
	struct
	{
		int mode; // 0 = off, 1 = auto, 2 = force
		bool locked;

		//! Ring of recent frames since the last change of rate: missed when unlocked, fitting when locked.
		bool window[ASW_LOCK_WINDOW];
		uint32_t count;
		uint32_t next;
		uint32_t set_count;

		//! Predicted display time of the previous completed frame, zero if none.
		int64_t last_display_ns;
		//! When the application last woke up, zero if it never has.
		int64_t woke_ns;
		//! From waking up to asking for the next frame, which includes work done after delivering the frame.
		int64_t loop_ns;
		//! When the rate last changed, zero if it never has.
		int64_t changed_ns;
		//! How long the current or next lock is held for at least.
		int64_t hold_ns;
	} asw;
};


/*
 *
 * Helpers
 *
 */

static inline struct pacing_app *
pacing_app(struct u_pacing_app *upa)
{
	return (struct pacing_app *)upa;
}

static inline const char *
state_to_str(enum u_pa_state state)
{
	switch (state) {
	case U_PA_READY: return "U_PA_READY";
	case U_RT_WAIT_LEFT: return "U_RT_WAIT_LEFT";
	case U_RT_PREDICTED: return "U_RT_PREDICTED";
	case U_RT_BEGUN: return "U_RT_BEGUN";
	case U_RT_DELIVERED: return "U_RT_DELIVERED";
	case U_RT_GPU_DONE: return "U_RT_GPU_DONE";
	default: return "UNKNOWN";
	}
}

static inline const char *
point_to_str(enum u_timing_point point)
{
	switch (point) {
	case U_TIMING_POINT_WAKE_UP: return "U_TIMING_POINT_WAKE_UP";
	case U_TIMING_POINT_BEGIN: return "U_TIMING_POINT_BEGIN";
	case U_TIMING_POINT_SUBMIT_BEGIN: return "U_TIMING_POINT_SUBMIT_BEGIN";
	case U_TIMING_POINT_SUBMIT_END: return "U_TIMING_POINT_SUBMIT_END";
	default: return "UNKNOWN";
	}
}

#define DEBUG_PRINT_ID(ID) UPA_LOG_T("%" PRIi64, ID)
#define DEBUG_PRINT_ID_FRAME(ID, F) UPA_LOG_T("%" PRIi64 " (%" PRIi64 ", %s)", ID, F->frame_id, state_to_str(F->state))
#define DEBUG_PRINT_ID_FRAME_POINT(ID, F, P)                                                                           \
	UPA_LOG_T("%" PRIi64 " (%" PRIi64 ", %s) %s", frame_id, F->frame_id, state_to_str(F->state), point_to_str(P));

#define GET_INDEX_FROM_ID(RT, ID) ((int64_t)(ID) % FRAME_COUNT)

#define IIR_ALPHA_LT 0.8
#define IIR_ALPHA_GT 0.8

static void
do_iir_filter(int64_t *target, double alpha_lt, double alpha_gt, int64_t sample)
{
	int64_t t = *target;
	double alpha = t < sample ? alpha_lt : alpha_gt;
	double a = time_ns_to_s(t) * alpha;
	double b = time_ns_to_s(sample) * (1.0 - alpha);
	*target = time_s_to_ns(a + b);
}

static int64_t
display_period(const struct pacing_app *pa)
{
	return pa->last_input.predicted_display_period_ns;
}

static int64_t
min_app_time(const struct pacing_app *pa)
{
	return (int64_t)(pa->min_app_time_ms.val * (double)U_TIME_1MS_IN_NS);
}

static int64_t
min_margin_time(const struct pacing_app *pa)
{
	return (int64_t)(pa->min_margin_ms.val * (double)U_TIME_1MS_IN_NS);
}

static int64_t
margin_time(const struct pacing_app *pa)
{
	int64_t min_ns = min_margin_time(pa);
	if (!pa->adaptive.enabled || pa->adaptive.margin_ns < min_ns) {
		return min_ns;
	}
	return pa->adaptive.margin_ns;
}

static int
compare_i64(const void *a, const void *b)
{
	int64_t x = *(const int64_t *)a;
	int64_t y = *(const int64_t *)b;
	return (x > y) - (x < y);
}

static void
adaptive_margin_update(struct pacing_app *pa, int64_t overshoot_ns)
{
	pa->adaptive.overshoot_ns[pa->adaptive.next] = overshoot_ns;
	pa->adaptive.next = (pa->adaptive.next + 1) % ADAPTIVE_WINDOW;
	if (pa->adaptive.count < ADAPTIVE_WINDOW) {
		pa->adaptive.count++;
	}
	if (pa->adaptive.count < ADAPTIVE_MIN_SAMPLES) {
		return;
	}

	int64_t sorted[ADAPTIVE_WINDOW];
	uint32_t n = pa->adaptive.count;
	memcpy(sorted, pa->adaptive.overshoot_ns, n * sizeof(sorted[0]));
	qsort(sorted, n, sizeof(sorted[0]), compare_i64);

	// Smallest sample with at least `quantile` of the window at or below it.
	double rank = pa->adaptive.quantile * (double)n;
	uint32_t index = rank <= 1.0 ? 0 : (uint32_t)(rank + 0.999999) - 1;
	if (index >= n) {
		index = n - 1;
	}

	int64_t target_ns = sorted[index] + ADAPTIVE_PAD_NS;
	int64_t min_ns = min_margin_time(pa);
	if (target_ns < min_ns) {
		target_ns = min_ns;
	}
	if (target_ns > pa->adaptive.max_ns) {
		target_ns = pa->adaptive.max_ns;
	}

	int64_t current_ns = margin_time(pa);
	if (target_ns >= current_ns) {
		pa->adaptive.margin_ns = target_ns;
	} else {
		int64_t lowered_ns = current_ns - ADAPTIVE_FALL_NS;
		pa->adaptive.margin_ns = lowered_ns > target_ns ? lowered_ns : target_ns;
	}
}

static int64_t
last_sample_displayed(const struct pacing_app *pa)
{
	return pa->last_input.predicted_display_time_ns;
}

static int64_t
last_return_predicted_display(const struct pacing_app *pa)
{
	return pa->last_returned_ns;
}

static int64_t
total_app_time_ns(const struct pacing_app *pa)
{
	int64_t total_ns = pa->app.cpu_time_ns + pa->app.draw_time_ns + pa->app.gpu_time_ns;
	int64_t min_ns = min_app_time(pa);

	if (total_ns < min_ns) {
		total_ns = min_ns;
	}

	return total_ns;
}

static int64_t
total_compositor_time_ns(const struct pacing_app *pa)
{
	return margin_time(pa) + pa->last_input.extra_ns;
}

static int64_t
total_app_and_compositor_time_ns(const struct pacing_app *pa)
{
	return total_app_time_ns(pa) + total_compositor_time_ns(pa);
}

static void
asw_reset_window(struct pacing_app *pa)
{
	U_ZERO_ARRAY(pa->asw.window);
	pa->asw.count = 0;
	pa->asw.next = 0;
	pa->asw.set_count = 0;
}

static void
asw_push(struct pacing_app *pa, uint32_t window_size, bool value)
{
	assert(window_size <= ASW_LOCK_WINDOW);
	bool *slot = &pa->asw.window[pa->asw.next];
	pa->asw.set_count += (value ? 1 : 0) - (*slot ? 1 : 0);
	*slot = value;
	pa->asw.next = (pa->asw.next + 1) % window_size;
	if (pa->asw.count < window_size) {
		pa->asw.count++;
	}
}

static void
asw_set_locked(struct pacing_app *pa, bool locked, int64_t when_ns)
{
	U_LOG_I("App pacing: ASW half-rate %s (%u of %u frames %s)", locked ? "locked" : "unlocked", pa->asw.set_count,
	        pa->asw.count, locked ? "missed" : "fit one period");
	pa->asw.locked = locked;
	pa->asw.changed_ns = when_ns;
	asw_reset_window(pa);
}

//! Updates the automatic half-rate lock with a completed frame.
static void
asw_auto_update(struct pacing_app *pa, const struct u_pa_frame *f)
{
	int64_t period_ns = display_period(pa);
	if (period_ns <= 0) {
		return;
	}

	int64_t when_ns = f->when.gpu_done_ns;
	int64_t last_display_ns = pa->asw.last_display_ns;
	pa->asw.last_display_ns = f->predicted_display_time_ns;

	if (pa->asw.locked) {
		// CPU and GPU work overlap, so the busier one limits the rate.
		int64_t cpu_ns = f->when.delivered_ns - f->when.wait_woke_ns;
		int64_t gpu_ns = f->when.gpu_done_ns - f->when.delivered_ns;
		int64_t busiest_ns = cpu_ns > gpu_ns ? cpu_ns : gpu_ns;
		busiest_ns = pa->asw.loop_ns > busiest_ns ? pa->asw.loop_ns : busiest_ns;
		asw_push(pa, ASW_UNLOCK_WINDOW, busiest_ns < period_ns);

		if (pa->asw.count == ASW_UNLOCK_WINDOW && pa->asw.set_count >= ASW_UNLOCK_FITTING &&
		    when_ns - pa->asw.changed_ns >= pa->asw.hold_ns) {
			asw_set_locked(pa, false, when_ns);
		}
		return;
	}

	if (last_display_ns == 0) {
		return; // Nothing to compare the first frame with.
	}

	// Half a display period absorbs small shifts of the predicted times.
	int64_t step_ns = f->predicted_display_time_ns - last_display_ns;
	bool skipped = step_ns > f->predicted_display_period_ns + period_ns / 2;
	bool late = when_ns > f->predicted_display_time_ns - pa->last_input.extra_ns;
	asw_push(pa, ASW_LOCK_WINDOW, skipped || late);

	if (pa->asw.count < ASW_LOCK_WINDOW || pa->asw.set_count < ASW_LOCK_MISSED) {
		return;
	}

	bool soon = pa->asw.changed_ns != 0 && when_ns - pa->asw.changed_ns < ASW_RELOCK_SOON_NS;
	int64_t hold_ns = soon ? pa->asw.hold_ns * 2 : ASW_MIN_HOLD_NS;
	pa->asw.hold_ns = hold_ns < ASW_MAX_HOLD_NS ? hold_ns : ASW_MAX_HOLD_NS;
	asw_set_locked(pa, true, when_ns);
}

static int64_t
calc_app_period(const struct pacing_app *pa, int64_t display_period_ns)
{
	// Calculate the using both values separately.
	int64_t app_period_ns = display_period_ns;

	if (pa->asw.mode == 2 || (pa->asw.mode == 1 && pa->asw.locked)) {
		app_period_ns = display_period_ns * 2;
	}

	/*
	 * We can either limit the application to a calculated frame rate that
	 * depends on it's total frame time. Or we try to use the minimal frame
	 * period, aka the compositor's frame period. This will use more power.
	 */
	if (pa->use_min_frame_period) {
		return app_period_ns;
	}

	while (pa->app.cpu_time_ns > app_period_ns) {
		app_period_ns += display_period_ns;
	}

	while (pa->app.draw_time_ns > app_period_ns) {
		app_period_ns += display_period_ns;
	}

	while (pa->app.gpu_time_ns > app_period_ns) {
		app_period_ns += display_period_ns;
	}

	return app_period_ns;
}

static int64_t
predict_display_time(const struct pacing_app *pa, int64_t now_ns, int64_t display_period_ns, int64_t app_period_ns)
{

	// Total app and compositor time to produce a frame
	int64_t app_and_compositor_time_ns = total_app_and_compositor_time_ns(pa);

	// Start from the last time that the driver displayed something.
	int64_t val = last_sample_displayed(pa);

	// Return a display slot at least one app period after the last returned
	// display time. Step on the display grid: stepping by the app period from
	// the compositor's latest sample skips an extra display period whenever
	// that sample and the last returned time are an odd number of display
	// periods apart (for example 2/3 refresh alternation at 120 Hz). Half a
	// display period absorbs small shifts of the sample.
	int64_t earliest_ns = last_return_predicted_display(pa) + app_period_ns - (display_period_ns / 2);
	while (val <= earliest_ns) {
		val += display_period_ns;
	}

	int64_t period_ns;
	if (debug_get_bool_option_align_predicted_display_time_to_app_period()) {
		period_ns = app_period_ns;
	} else {
		period_ns = display_period_ns;
	}

	// Have to have enough time to perform app work.
	while ((val - app_and_compositor_time_ns) <= now_ns) {
		val += period_ns;
	}

	return val;
}

static bool
should_return_immediately(int64_t frame_time_ns, int64_t display_period_ns)
{
	if (debug_get_bool_option_immediate_wait_frame_return()) {
		return true;
	}

	if (debug_get_bool_option_immediate_wait_frame_return_below_refresh()) {
		int64_t with_margin_ns = frame_time_ns + IMMEDIATE_WAIT_FRAME_RETURN_MARGIN_NS;

		if (with_margin_ns > display_period_ns) {
			return true;
		}
	}

	return false;
}


/*
 *
 * Metrics and tracing.
 *
 */

static void
do_metrics(struct pacing_app *pa, struct u_pa_frame *f, bool discarded)
{
	if (!u_metrics_is_active()) {
		return;
	}

	struct u_metrics_session_frame umsf = {
	    .session_id = pa->session_id,
	    .frame_id = f->frame_id,
	    .predicted_frame_time_ns = f->predicted_frame_time_ns,
	    .predicted_wake_up_time_ns = f->predicted_wake_up_time_ns,
	    .predicted_gpu_done_time_ns = f->predicted_gpu_done_time_ns,
	    .predicted_display_time_ns = f->predicted_display_time_ns,
	    .predicted_display_period_ns = f->predicted_display_period_ns,
	    .display_time_ns = f->display_time_ns,
	    .when_predicted_ns = f->when.predicted_ns,
	    .when_wait_woke_ns = f->when.wait_woke_ns,
	    .when_begin_ns = f->when.begin_ns,
	    .when_delivered_ns = f->when.delivered_ns,
	    .when_gpu_done_ns = f->when.gpu_done_ns,
	    .discarded = discarded,
	};

	u_metrics_write_session_frame(&umsf);
}

static void
do_tracing(struct pacing_app *pa, struct u_pa_frame *f)
{
	if (!U_TRACE_CATEGORY_IS_ENABLED(timing)) {
		return;
	}

#ifdef U_TRACE_TRACY // Uses Tracy specific things.
	int64_t cpu_ns = f->when.begin_ns - f->when.wait_woke_ns;
	TracyCPlot("App CPU(ms)", time_ns_to_ms_f(cpu_ns));

	int64_t draw_ns = f->when.delivered_ns - f->when.begin_ns;
	TracyCPlot("App Draw(ms)", time_ns_to_ms_f(draw_ns));

	int64_t gpu_ns = f->when.gpu_done_ns - f->when.delivered_ns;
	TracyCPlot("App GPU(ms)", time_ns_to_ms_f(gpu_ns));

	int64_t frame_ns = f->when.gpu_done_ns - f->when.wait_woke_ns;
	TracyCPlot("App Frame(ms)", time_ns_to_ms_f(frame_ns));

	int64_t wake_diff_ns = (int64_t)f->when.wait_woke_ns - (int64_t)f->predicted_wake_up_time_ns;
	TracyCPlot("App Wake Diff(ms)", time_ns_to_ms_f(wake_diff_ns));

	int64_t gpu_diff_ns = (int64_t)f->when.gpu_done_ns - (int64_t)f->predicted_gpu_done_time_ns;
	TracyCPlot("App Frame Diff(ms)", time_ns_to_ms_f(gpu_diff_ns));
#endif

#ifdef U_TRACE_PERCETTO // Uses Percetto specific things.
#define TE_BEG(TRACK, TIME, NAME) U_TRACE_EVENT_BEGIN_ON_TRACK_DATA(timing, TRACK, TIME, NAME, PERCETTO_I(f->frame_id))
#define TE_END(TRACK, TIME) U_TRACE_EVENT_END_ON_TRACK(timing, TRACK, TIME)

	TE_BEG(pa_cpu, f->when.predicted_ns, "sleep");
	TE_END(pa_cpu, f->when.wait_woke_ns);

	int64_t cpu_start_ns = f->when.wait_woke_ns + 1;
	TE_BEG(pa_cpu, cpu_start_ns, "cpu");
	TE_END(pa_cpu, f->when.begin_ns);

	TE_BEG(pa_draw, f->when.begin_ns, "draw");
	if (f->when.begin_ns > f->predicted_gpu_done_time_ns) {
		TE_BEG(pa_draw, f->when.begin_ns, "late");
		TE_END(pa_draw, f->when.delivered_ns);
	} else if (f->when.delivered_ns > f->predicted_gpu_done_time_ns) {
		TE_BEG(pa_draw, f->predicted_gpu_done_time_ns, "late");
		TE_END(pa_draw, f->when.delivered_ns);
	}
	TE_END(pa_draw, f->when.delivered_ns);

	TE_BEG(pa_wait, f->when.delivered_ns, "wait");
	if (f->when.delivered_ns > f->predicted_gpu_done_time_ns) {
		TE_BEG(pa_wait, f->when.delivered_ns, "late");
		TE_END(pa_wait, f->when.gpu_done_ns);
	} else if (f->when.delivered_ns > f->predicted_gpu_done_time_ns) {
		TE_BEG(pa_wait, f->predicted_gpu_done_time_ns, "late");
		TE_END(pa_wait, f->when.gpu_done_ns);
	}
	TE_END(pa_wait, f->when.gpu_done_ns);

#undef TE_BEG
#undef TE_END
#endif
}


/*
 *
 * Member functions.
 *
 */

static void
pa_predict(struct u_pacing_app *upa,
           int64_t now_ns,
           int64_t *out_frame_id,
           int64_t *out_wake_up_time,
           int64_t *out_predicted_display_time,
           int64_t *out_predicted_display_period)
{
	struct pacing_app *pa = pacing_app(upa);

	int64_t frame_id = ++pa->frame_counter;
	*out_frame_id = frame_id;

	if (pa->asw.woke_ns != 0) {
		pa->asw.loop_ns = now_ns - pa->asw.woke_ns;
	}

	DEBUG_PRINT_ID(frame_id);

	// Error checking.
	int64_t display_period_ns = display_period(pa);
	if (display_period_ns == 0) {
		assert(false && "Have not yet received and samples from timing driver.");
		display_period_ns = U_TIME_1MS_IN_NS * 16; // Sure
	}

	int64_t app_period_ns = calc_app_period(pa, display_period_ns);

	int64_t predict_ns = predict_display_time(pa, now_ns, display_period_ns, app_period_ns);
	// How long we think the frame should take.
	int64_t frame_time_ns = total_app_time_ns(pa);
	// When should the client wake up.
	int64_t wake_up_time_ns;

	/*
	 * We can either wake the app to render as fast as possible or at the
	 * predicted time period minus some app and compositor time.
	 * The former uses substantially more power but is sometimes useful in debugging
	 *.or as a workaround.
	 */
	if (should_return_immediately(frame_time_ns, display_period_ns)) {
		wake_up_time_ns = now_ns;
	} else {
		wake_up_time_ns = predict_ns - total_app_and_compositor_time_ns(pa);
	}

	// When the client's GPU work should have completed.
	int64_t gpu_done_time_ns = wake_up_time_ns + total_app_time_ns(pa);

	pa->last_returned_ns = predict_ns;

	*out_wake_up_time = wake_up_time_ns;
	*out_predicted_display_time = predict_ns;
	*out_predicted_display_period = app_period_ns;

	size_t index = GET_INDEX_FROM_ID(pa, frame_id);
	struct u_pa_frame *f = &pa->frames[index];
	assert(f->frame_id == -1);
	assert(f->state == U_PA_READY);

	f->state = U_RT_PREDICTED;
	f->frame_id = frame_id;
	f->predicted_frame_time_ns = frame_time_ns;
	f->predicted_wake_up_time_ns = wake_up_time_ns;
	f->predicted_gpu_done_time_ns = gpu_done_time_ns;
	f->predicted_display_time_ns = predict_ns;
	f->predicted_display_period_ns = app_period_ns;
	f->when.predicted_ns = now_ns;

	macos_app_pacing_trace_event("predict", pa->session_id, frame_id, now_ns, wake_up_time_ns, predict_ns,
	                             app_period_ns, 0, pa->app.cpu_time_ns, pa->app.draw_time_ns, pa->app.gpu_time_ns,
	                             0, 0, 0, margin_time(pa));

#ifdef U_TRACE_TRACY // Uses Tracy specific things.
	TracyCPlot("App time(ms)", time_ns_to_ms_f(total_app_time_ns(pa)));
#endif
}

static void
pa_mark_point(struct u_pacing_app *upa, int64_t frame_id, enum u_timing_point point, int64_t when_ns)
{
	struct pacing_app *pa = pacing_app(upa);

	size_t index = GET_INDEX_FROM_ID(pa, frame_id);
	struct u_pa_frame *f = &pa->frames[index];

	DEBUG_PRINT_ID_FRAME_POINT(frame_id, f, point);

	if (f->frame_id != frame_id) {
		UPA_LOG_E("frame_id mismatch at point %d: expected=%" PRId64 " got=%" PRId64 " index=%zu state=%d",
		          point, f->frame_id, frame_id, index, f->state);
	}
	assert(f->frame_id == frame_id);

	switch (point) {
	case U_TIMING_POINT_WAKE_UP:
		assert(f->state == U_RT_PREDICTED);

		f->when.wait_woke_ns = when_ns;
		pa->asw.woke_ns = when_ns;
		f->state = U_RT_WAIT_LEFT;
		break;
	case U_TIMING_POINT_BEGIN:
		assert(f->state == U_RT_WAIT_LEFT);

		f->when.begin_ns = when_ns;
		f->state = U_RT_BEGUN;
		break;
	case U_TIMING_POINT_SUBMIT_BEGIN:
	case U_TIMING_POINT_SUBMIT_END:
	default: assert(false);
	}
}

static void
pa_mark_discarded(struct u_pacing_app *upa, int64_t frame_id, int64_t when_ns)
{
	struct pacing_app *pa = pacing_app(upa);

	size_t index = GET_INDEX_FROM_ID(pa, frame_id);
	struct u_pa_frame *f = &pa->frames[index];

	DEBUG_PRINT_ID_FRAME(frame_id, f);

	assert(f->frame_id == frame_id);
	assert(f->state == U_RT_WAIT_LEFT || f->state == U_RT_BEGUN);

	// Update all data.
	f->when.delivered_ns = when_ns;

	// Write out metrics data.
	do_metrics(pa, f, true);

	// Reset the frame.
	U_ZERO(f); // Zero for metrics
	f->state = U_PA_READY;
	f->frame_id = -1;
}

static void
pa_mark_delivered(struct u_pacing_app *upa, int64_t frame_id, int64_t when_ns, int64_t display_time_ns)
{
	struct pacing_app *pa = pacing_app(upa);

	size_t index = GET_INDEX_FROM_ID(pa, frame_id);
	struct u_pa_frame *f = &pa->frames[index];

	DEBUG_PRINT_ID_FRAME(frame_id, f);

	assert(f->frame_id == frame_id);
	assert(f->state == U_RT_BEGUN);

	// Update all data.
	f->when.delivered_ns = when_ns;
	f->display_time_ns = display_time_ns;
	f->state = U_RT_DELIVERED;

	int64_t cpu_actual_ns = f->when.begin_ns - f->when.wait_woke_ns;
	int64_t draw_actual_ns = f->when.delivered_ns - f->when.begin_ns;
	macos_app_pacing_trace_event("delivered", pa->session_id, frame_id, when_ns, f->predicted_wake_up_time_ns,
	                             f->predicted_display_time_ns, f->predicted_display_period_ns, display_time_ns,
	                             pa->app.cpu_time_ns, pa->app.draw_time_ns, pa->app.gpu_time_ns, cpu_actual_ns,
	                             draw_actual_ns, 0, margin_time(pa));
}

static void
pa_mark_gpu_done(struct u_pacing_app *upa, int64_t frame_id, int64_t when_ns)
{
	struct pacing_app *pa = pacing_app(upa);

	size_t index = GET_INDEX_FROM_ID(pa, frame_id);
	struct u_pa_frame *f = &pa->frames[index];

	DEBUG_PRINT_ID_FRAME(frame_id, f);

	assert(f->frame_id == frame_id);
	assert(f->state == U_RT_DELIVERED);

	// Update all data.
	f->when.gpu_done_ns = when_ns;
	f->state = U_RT_GPU_DONE;


	/*
	 * Process data.
	 */

	int64_t diff_ns = f->predicted_gpu_done_time_ns - when_ns;
	bool late = false;
	if (diff_ns < 0) {
		diff_ns = -diff_ns;
		late = true;
	}

	int64_t diff_cpu_ns = f->when.begin_ns - f->when.wait_woke_ns;
	int64_t diff_draw_ns = f->when.delivered_ns - f->when.begin_ns;
	int64_t diff_gpu_ns = f->when.gpu_done_ns - f->when.delivered_ns;

	UPA_LOG_D(
	    "Delivered frame %.2fms %s."                                          //
	    "\n\tperiod: %.2f"                                                    //
	    "\n\tcpu  o: %.2f, n: %.2f"                                           //
	    "\n\tdraw o: %.2f, n: %.2f"                                           //
	    "\n\tgpu  o: %.2f, n: %.2f",                                          //
	    time_ns_to_ms_f(diff_ns), late ? "late" : "early",                    //
	    time_ns_to_ms_f(f->predicted_display_period_ns),                      //
	    time_ns_to_ms_f(pa->app.cpu_time_ns), time_ns_to_ms_f(diff_cpu_ns),   //
	    time_ns_to_ms_f(pa->app.draw_time_ns), time_ns_to_ms_f(diff_draw_ns), //
	    time_ns_to_ms_f(pa->app.gpu_time_ns), time_ns_to_ms_f(diff_gpu_ns));  //

	do_iir_filter(&pa->app.cpu_time_ns, IIR_ALPHA_LT, IIR_ALPHA_GT, diff_cpu_ns);
	do_iir_filter(&pa->app.draw_time_ns, IIR_ALPHA_LT, IIR_ALPHA_GT, diff_draw_ns);
	do_iir_filter(&pa->app.gpu_time_ns, IIR_ALPHA_LT, IIR_ALPHA_GT, diff_gpu_ns);

	if (pa->adaptive.enabled) {
		adaptive_margin_update(pa, when_ns - f->predicted_gpu_done_time_ns);
	}

	if (pa->asw.mode == 1) {
		asw_auto_update(pa, f);
	}

	macos_app_pacing_trace_event("gpu_done", pa->session_id, frame_id, when_ns, f->predicted_wake_up_time_ns,
	                             f->predicted_display_time_ns, f->predicted_display_period_ns, f->display_time_ns,
	                             pa->app.cpu_time_ns, pa->app.draw_time_ns, pa->app.gpu_time_ns, diff_cpu_ns,
	                             diff_draw_ns, diff_gpu_ns, margin_time(pa));

	// Write out metrics and tracing data.
	do_metrics(pa, f, false);
	do_tracing(pa, f);

#ifndef VALIDATE_LATCHED_AND_RETIRED
	// Reset the frame.
	U_ZERO(f); // Zero for metrics
	f->state = U_PA_READY;
	f->frame_id = -1;
#endif
}

static void
pa_latched(struct u_pacing_app *upa, int64_t frame_id, int64_t when_ns, int64_t system_frame_id)
{
	struct pacing_app *pa = pacing_app(upa);

#ifdef VALIDATE_LATCHED_AND_RETIRED
	size_t index = GET_INDEX_FROM_ID(pa, frame_id);
	struct u_pa_frame *f = &pa->frames[index];
	assert(f->frame_id == frame_id);
	assert(f->state == U_RT_GPU_DONE);
#else
	(void)pa;
#endif

	struct u_metrics_used umu = {
	    .session_id = pa->session_id,
	    .session_frame_id = frame_id,
	    .system_frame_id = system_frame_id,
	    .when_ns = when_ns,
	};

	u_metrics_write_used(&umu);
}

static void
pa_retired(struct u_pacing_app *upa, int64_t frame_id, int64_t when_ns)
{
	struct pacing_app *pa = pacing_app(upa);

#ifdef VALIDATE_LATCHED_AND_RETIRED
	size_t index = GET_INDEX_FROM_ID(pa, frame_id);
	struct u_pa_frame *f = &pa->frames[index];
	assert(f->frame_id == frame_id);
	assert(f->state == U_RT_GPU_DONE || f->state == U_RT_DELIVERED);

	// Reset the frame.
	U_ZERO(f); // Zero for metrics
	f->state = U_PA_READY;
	f->frame_id = -1;
#else
	(void)pa;
#endif
}

static void
pa_info(struct u_pacing_app *upa,
        int64_t predicted_display_time_ns,
        int64_t predicted_display_period_ns,
        int64_t extra_ns)
{
	struct pacing_app *pa = pacing_app(upa);

	pa->last_input.predicted_display_time_ns = predicted_display_time_ns;
	pa->last_input.predicted_display_period_ns = predicted_display_period_ns;
	pa->last_input.extra_ns = extra_ns;
}

static void
pa_set_use_min_frame_period(struct u_pacing_app *upa, bool enabled)
{
	struct pacing_app *pa = pacing_app(upa);
	pa->use_min_frame_period = enabled;
}

static void
pa_set_asw_mode(struct u_pacing_app *upa, int mode)
{
	struct pacing_app *pa = pacing_app(upa);
	U_ZERO(&pa->asw);
	pa->asw.mode = (mode >= 0 && mode <= 2) ? mode : 0;
	pa->asw.locked = (pa->asw.mode == 2);
}

static void
pa_destroy(struct u_pacing_app *upa)
{
	u_var_remove_root(upa);

	free(upa);
}

static xrt_result_t
pa_create(int64_t session_id, struct u_pacing_app **out_upa)
{
	struct pacing_app *pa = U_TYPED_CALLOC(struct pacing_app);
	pa->base.predict = pa_predict;
	pa->base.mark_point = pa_mark_point;
	pa->base.mark_discarded = pa_mark_discarded;
	pa->base.mark_delivered = pa_mark_delivered;
	pa->base.mark_gpu_done = pa_mark_gpu_done;
	pa->base.latched = pa_latched;
	pa->base.retired = pa_retired;
	pa->base.info = pa_info;
	pa->base.set_use_min_frame_period = pa_set_use_min_frame_period;
	pa->base.set_asw_mode = pa_set_asw_mode;
	pa->base.destroy = pa_destroy;
	pa->session_id = session_id;
	pa->app.cpu_time_ns = U_TIME_1MS_IN_NS * 2;
	pa->app.draw_time_ns = U_TIME_1MS_IN_NS * 2;
	pa->use_min_frame_period = debug_get_bool_option_use_min_frame_period();

	pa->min_margin_ms = (struct u_var_draggable_f32){
	    .val = debug_get_float_option_min_margin_ms(),
	    .min = 1.0, // This can never be negative.
	    .step = 1.0,
	    .max = +120.0, // There are some really slow applications out there.
	};

	pa->min_app_time_ms = (struct u_var_draggable_f32){
	    .val = (float)debug_get_float_option_min_app_time_ms(),
	    .min = 1.0, // This can never be negative.
	    .step = 1.0,
	    .max = +120.0, // There are some really slow applications out there.
	};

	pa->adaptive.enabled = debug_get_bool_option("U_PACING_APP_ADAPTIVE_MARGIN", ADAPTIVE_DEFAULT);
	if (pa->adaptive.enabled) {
		double quantile = debug_get_float_option("U_PACING_APP_ADAPTIVE_QUANTILE", 0.98f);
		if (!(quantile >= 0.5 && quantile <= 0.999)) {
			U_LOG_W("U_PACING_APP_ADAPTIVE_QUANTILE=%g outside 0.5-0.999; using 0.98", quantile);
			quantile = 0.98;
		}
		double max_ms = debug_get_float_option("U_PACING_APP_MAX_MARGIN_MS", 10.0f);
		if (!(max_ms >= pa->min_margin_ms.val && max_ms <= 120.0)) {
			U_LOG_W("U_PACING_APP_MAX_MARGIN_MS=%g outside minimum margin-120 ms; using 10", max_ms);
			max_ms = 10.0 > pa->min_margin_ms.val ? 10.0 : pa->min_margin_ms.val;
		}
		pa->adaptive.quantile = quantile;
		pa->adaptive.max_ns = (int64_t)(max_ms * (double)U_TIME_1MS_IN_NS);
		U_LOG_W("App pacing: adaptive margin quantile=%.3f min=%.2fms max=%.2fms window=%d", quantile,
		        pa->min_margin_ms.val, max_ms, ADAPTIVE_WINDOW);
	}

	const char *asw_mode = getenv("U_PACING_APP_ASW_MODE");
	if (asw_mode != NULL) {
		if (strcmp(asw_mode, "auto") == 0 || strcmp(asw_mode, "1") == 0) {
			pa->asw.mode = 1;
		} else if (strcmp(asw_mode, "force") == 0) {
			pa->asw.mode = 2;
			pa->asw.locked = true;
		}
	}

	for (size_t i = 0; i < ARRAY_SIZE(pa->frames); i++) {
		pa->frames[i].state = U_PA_READY;
		pa->frames[i].frame_id = -1;
	}

	// U variable tracking.
	u_var_add_root(pa, "App timing info", true);
	u_var_add_draggable_f32(pa, &pa->min_margin_ms, "Minimum margin(ms)");
	u_var_add_draggable_f32(pa, &pa->min_app_time_ms, "Minimum app time(ms)");
	u_var_add_ro_i64_ns(pa, &pa->app.cpu_time_ns, "CPU time");
	u_var_add_ro_i64_ns(pa, &pa->app.draw_time_ns, "Draw time");
	u_var_add_ro_i64_ns(pa, &pa->app.gpu_time_ns, "GPU time");
	u_var_add_ro_i64_ns(pa, &pa->adaptive.margin_ns, "Adaptive margin");

	*out_upa = &pa->base;

	return XRT_SUCCESS;
}


/*
 *
 * Factory functions.
 *
 */

static xrt_result_t
paf_create(struct u_pacing_app_factory *upaf, struct u_pacing_app **out_upa)
{
	static int64_t session_id_gen = 0; // For now until global session id is introduced.

	return pa_create(session_id_gen++, out_upa);
}

static void
paf_destroy(struct u_pacing_app_factory *upaf)
{
	free(upaf);
}


/*
 *
 * 'Exported' functions.
 *
 */

xrt_result_t
u_pa_factory_create(struct u_pacing_app_factory **out_upaf)
{
	struct u_pacing_app_factory *upaf = U_TYPED_CALLOC(struct u_pacing_app_factory);
	upaf->create = paf_create;
	upaf->destroy = paf_destroy;

	*out_upaf = upaf;

	return XRT_SUCCESS;
}
