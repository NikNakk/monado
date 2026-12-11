// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#pragma once

// Included by the PS VR2 diagnostic client after its shared OpenXR and gaze helpers.

static void
create_eye_setup_controls(application &app)
{
	check_xr(app.xr.string_to_path(app.instance, "/user/hand/left", &app.controller_hand_paths[0]),
	         "xrStringToPath(left hand)");
	check_xr(app.xr.string_to_path(app.instance, "/user/hand/right", &app.controller_hand_paths[1]),
	         "xrStringToPath(right hand)");
	XrActionSetCreateInfo set_info = xr_struct<XrActionSetCreateInfo>(XR_TYPE_ACTION_SET_CREATE_INFO);
	snprintf(set_info.actionSetName, XR_MAX_ACTION_SET_NAME_SIZE, "eye_setup");
	snprintf(set_info.localizedActionSetName, XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE, "PS VR2 eye setup");
	check_xr(app.xr.create_action_set(app.instance, &set_info, &app.controller_action_set),
	         "xrCreateActionSet(eye setup)");
	app.controller_primary_action =
	    create_controller_action(app, "continue", "Continue", XR_ACTION_TYPE_BOOLEAN_INPUT);
	app.controller_secondary_action = create_controller_action(app, "back", "Back", XR_ACTION_TYPE_BOOLEAN_INPUT);

	XrPath profile = XR_NULL_PATH, select = XR_NULL_PATH, menu = XR_NULL_PATH;
	check_xr(app.xr.string_to_path(app.instance, "/interaction_profiles/khr/simple_controller", &profile),
	         "xrStringToPath(simple controller)");
	check_xr(app.xr.string_to_path(app.instance, "/user/hand/right/input/select/click", &select),
	         "xrStringToPath(select)");
	check_xr(app.xr.string_to_path(app.instance, "/user/hand/right/input/menu/click", &menu),
	         "xrStringToPath(menu)");
	const XrActionSuggestedBinding bindings[] = {{app.controller_primary_action, select},
	                                             {app.controller_secondary_action, menu}};
	auto suggested = xr_struct<XrInteractionProfileSuggestedBinding>(XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING);
	suggested.interactionProfile = profile;
	suggested.suggestedBindings = bindings;
	suggested.countSuggestedBindings = 2;
	check_xr(app.xr.suggest_interaction_profile_bindings(app.instance, &suggested),
	         "xrSuggestInteractionProfileBindings(eye setup)");
}

static bool
eye_setup_button(application &app, XrAction action)
{
	auto get_info = xr_struct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
	get_info.action = action;
	get_info.subactionPath = app.controller_hand_paths[1];
	auto state = xr_struct<XrActionStateBoolean>(XR_TYPE_ACTION_STATE_BOOLEAN);
	return app.xr.get_action_state_boolean(app.session, &get_info, &state) == XR_SUCCESS && state.isActive &&
	       state.currentState;
}

static float
eye_setup_spacing(const application &app)
{
	if (app.views.size() != 2) {
		return 0.0f;
	}
	const float mm =
	    1000.0f * simd_length(xr_position(app.views[0].pose.position) - xr_position(app.views[1].pose.position));
	return mm >= 58.5f && mm <= 72.5f ? mm : 0.0f;
}

static float
eye_setup_lens_spacing(const application &app)
{
	const float measured = app.eye_setup.fit_reading.lens_spacing_mm;
	return measured > 0 ? measured : eye_setup_spacing(app);
}

static void
report_eye_setup(const application &app, const char *phase)
{
	const auto &fit = app.eye_setup.fit;
	printf(
	    "{\"eye_setup\":\"%s\",\"lens_mm\":%.1f,\"completed_targets\":%zu,\"target_count\":%zu,"
	    "\"fit_rms_deg\":%.2f",
	    phase, eye_setup_lens_spacing(app), app.gaze_calibration.target_index, k_gaze_calibration_targets.size(),
	    std::hypot(fit.yaw_rms, fit.pitch_rms));
	if (app.eye_setup.mode == eye_setup_mode::lens) {
		const auto &reading = app.eye_setup.fit_reading;
		printf(
		    ",\"centring_available\":%s,\"lens_target\":%zu,\"lens_target_count\":%zu,\"lens_capture_retry\":%"
		    "s",
		    reading.available ? "true" : "false", app.eye_setup.lens_target + 1,
		    app.eye_setup.compensate_lens_gaze ? k_lens_fit_targets.size() : size_t{1},
		    app.eye_setup.lens_capture_retry ? "true" : "false");
		for (unsigned eye = 0; eye < 2; ++eye) {
			printf(",\"%s\":", eye == 0 ? "left_centring" : "right_centring");
			if ((reading.valid_eyes & (1u << eye)) != 0) {
				printf("{\"x_mm\":%.1f,\"y_mm\":%.1f}", reading.x_mm[eye], reading.y_mm[eye]);
			} else {
				printf("null");
			}
		}
	}
	puts("}");
	fflush(stdout);
}

static void
draw_eye_centring(diagnostic_scene &panel,
                  const eye_fit_reading &reading,
                  unsigned eye,
                  float x,
                  simd_float4 neutral,
                  simd_float4 green,
                  simd_float4 amber)
{
	constexpr float scale = 0.018f;
	constexpr float target_radius = 2.0f * scale;
	// Outline and centre tick are drawn even when we do not have a valid sample.
	for (float side : {-target_radius, target_radius}) {
		add_world_box(panel, x + side, 0.0f, 2.0f, make_float3(0.004f, 2 * target_radius, 0.004f), neutral);
		add_world_box(panel, x, side, 2.0f, make_float3(2 * target_radius, 0.004f, 0.004f), neutral);
	}
	add_world_box(panel, x, 0, 2.0f, make_float3(0.005f, 0.005f, 0.004f), neutral);
	const bool valid = (reading.valid_eyes & (1u << eye)) != 0;
	char label[45];
	if (valid) {
		const float dx = reading.x_mm[eye], dy = reading.y_mm[eye];
		const auto color = std::abs(dx) <= 2.0f && std::abs(dy) <= 2.0f ? green : amber;
		add_world_box(panel, x + scale * std::clamp(dx, -6.0f, 6.0f), scale * std::clamp(dy, -6.0f, 6.0f),
		              1.99f, make_float3(0.016f, 0.016f, 0.005f), color);
		snprintf(label, sizeof(label), "%s  X%+.1f  Y%+.1f", eye == 0 ? "LEFT" : "RIGHT", dx, dy);
		add_world_text(panel, x, -0.15f, 2.0f, 0.005f, label, color);
	} else {
		add_world_text(panel, x, -0.15f, 2.0f, 0.005f, eye == 0 ? "LEFT  NO SAMPLE" : "RIGHT  NO SAMPLE",
		               neutral);
	}
}

static void
eye_setup_cross(diagnostic_scene &panel, float x, float y, float z, simd_float4 color)
{
	add_world_box(panel, x, y, z, make_float3(0.046f, 0.004f, 0.004f), color);
	add_world_box(panel, x, y, z, make_float3(0.004f, 0.046f, 0.004f), color);
}

static void
eye_setup_angles(float yaw, float pitch, float &x, float &y)
{
	constexpr float rad = (float)M_PI / 180.0f;
	x = 2.0f * std::tan(yaw * rad);
	y = 2.0f * std::tan(pitch * rad) / std::cos(yaw * rad);
}

static void
capture_lens_target(eye_setup_state &setup, XrTime now, const lens_fit_sample &sample, bool valid)
{
	constexpr XrDuration settle_time = 700000000;
	constexpr XrDuration time_limit = 5000000000;
	constexpr XrDuration sample_period = 50000000;
	constexpr size_t samples_required = 10;
	const XrDuration elapsed = now - setup.lens_target_started;
	if (elapsed >= time_limit) {
		setup.lens_target_started = 0;
		setup.lens_capture_retry = true;
		setup.lens_samples.clear();
		return;
	}
	if (elapsed < settle_time || now - setup.lens_last_sample < sample_period) {
		return;
	}
	setup.lens_last_sample = now;
	if (!valid || sample.fit.valid_eyes != 3 || sample.fit.lens_spacing_mm <= 0) {
		setup.lens_samples.clear();
		return;
	}
	if (!setup.lens_samples.empty()) {
		const auto &first = setup.lens_samples.front();
		bool steady = std::abs(first.fit.lens_spacing_mm - sample.fit.lens_spacing_mm) <= 0.3f &&
		              std::hypot(first.yaw - sample.yaw, first.pitch - sample.pitch) <= 3.0f;
		for (size_t eye = 0; eye < 2; ++eye) {
			steady &= std::hypot(first.fit.x_mm[eye] - sample.fit.x_mm[eye],
			                     first.fit.y_mm[eye] - sample.fit.y_mm[eye]) <= 1.5f;
		}
		if (!steady) {
			setup.lens_samples.clear();
		}
	}
	setup.lens_samples.push_back(sample);
	if (setup.lens_samples.size() < samples_required) {
		return;
	}

	lens_fit_sample mean{};
	mean.fit.available = true;
	mean.fit.valid_eyes = 3;
	for (const auto &measurement : setup.lens_samples) {
		mean.yaw += measurement.yaw / samples_required;
		mean.pitch += measurement.pitch / samples_required;
		mean.fit.lens_spacing_mm += measurement.fit.lens_spacing_mm / samples_required;
		for (size_t eye = 0; eye < 2; ++eye) {
			mean.fit.x_mm[eye] += measurement.fit.x_mm[eye] / samples_required;
			mean.fit.y_mm[eye] += measurement.fit.y_mm[eye] / samples_required;
		}
	}
	setup.lens_samples.clear();
	if (setup.lens_target == 0) {
		setup.held_lens_fit = mean.fit;
	}
	if (!setup.compensate_lens_gaze) {
		setup.lens_target_started = 0;
		return;
	}
	setup.lens_targets[setup.lens_target] = mean;
	if (setup.lens_target + 1 < setup.lens_targets.size()) {
		++setup.lens_target;
		setup.lens_target_started = now;
	} else {
		setup.lens_compensation = fit_lens_gaze(setup.lens_targets);
		setup.lens_target_started = 0;
		setup.lens_capture_retry = !setup.lens_compensation.has_value();
	}
}

static bool
eye_setup_stable(std::vector<float> samples)
{
	if (samples.size() < 25) {
		return false;
	}
	std::sort(samples.begin(), samples.end());
	const size_t tail = samples.size() / 10;
	return samples[samples.size() - tail - 1] - samples[tail] <= 4.0f;
}

static bool
eye_setup_same_prior(const gaze_calibration_state &state)
{
	gaze_calibration_state current;
	read_existing_gaze_calibration(current);
	return current.prior_loaded == state.prior_loaded && current.prior_yaw_gain == state.prior_yaw_gain &&
	       current.prior_pitch_gain == state.prior_pitch_gain &&
	       current.prior_yaw_offset_deg == state.prior_yaw_offset_deg &&
	       current.prior_pitch_offset_deg == state.prior_pitch_offset_deg;
}

static void
render_eye_setup(application &app, XrTime now, const XrPosef &head)
{
	auto &setup = app.eye_setup;
	setup.clarity_targets = {};
	auto &cal = app.gaze_calibration;
	diagnostic_scene panel;
	panel.origin = xr_position(head.position);
	panel.right = rotate_vector(head.orientation, make_float3(1, 0, 0));
	panel.up = rotate_vector(head.orientation, make_float3(0, 1, 0));
	panel.forward = rotate_vector(head.orientation, make_float3(0, 0, -1));
	const simd_float4 white = make_float4(0.89f, 0.94f, 1.0f, 1.0f);
	const simd_float4 muted = make_float4(0.48f, 0.62f, 0.71f, 1.0f);
	const simd_float4 cyan = make_float4(0.22f, 0.81f, 0.97f, 1.0f);
	const simd_float4 green = make_float4(0.45f, 0.98f, 0.71f, 1.0f);
	const simd_float4 amber = make_float4(1.0f, 0.71f, 0.36f, 1.0f);
	const auto text = [&](float y, float pixel, const char *label, simd_float4 color) {
		add_world_text(panel, 0, y, 2.0f, pixel, label, color);
	};
	const bool focused =
	    app.session_state == XR_SESSION_STATE_FOCUSED && sync_diagnostic_actions(app) == XR_SUCCESS;
	if (focused && setup.first_frame == 0) {
		setup.first_frame = now;
	}
	const bool primary = focused && eye_setup_button(app, app.controller_primary_action);
	const bool secondary = focused && eye_setup_button(app, app.controller_secondary_action);
	const bool advance = focused && setup.controls_released && primary && !setup.primary_down;
	const bool cancel = focused && setup.controls_released && secondary && !setup.secondary_down;
	if (!focused) {
		setup.controls_released = false;
		cal.target_started = 0;
		setup.lens_samples.clear();
		setup.lens_live_gaze_at = 0;
		if (setup.lens_target_started != 0) {
			setup.lens_target_started = now;
		}
	} else if (!primary && !secondary) {
		setup.controls_released = true;
	}
	setup.primary_down = primary;
	setup.secondary_down = secondary;
	if (cancel) {
		setup.done = setup.mode == eye_setup_mode::lens;
		setup.cancelled = !setup.done;
		app.exit_requested = true;
		return;
	}
	const char *progress = "waiting";
	char label[64];
	if (!focused) {
		text(0.16f, 0.008f, "EYE SETUP", white);
		text(0.02f, 0.006f, "WAITING FOR HEADSET FOCUS", amber);
	} else if (setup.mode == eye_setup_mode::lens) {
		setup.fit_monitor.start();
		lens_fit_sample live;
		live.fit = setup.fit_monitor.snapshot();
		const bool gaze_valid =
		    !setup.compensate_lens_gaze || locate_gaze_relative_to_view(app, now, &live.yaw, &live.pitch, true);
		if (advance) {
			setup.lens_target_started = setup.lens_target_started == 0 ? now : 0;
			setup.lens_target = 0;
			setup.lens_capture_retry = false;
			setup.lens_samples.clear();
			setup.held_lens_fit.reset();
			setup.lens_compensation.reset();
			setup.lens_live_gaze_at = 0;
		}
		setup.fit_reading = live.fit;
		if (setup.lens_target_started != 0) {
			progress = "ipd_capture";
			const auto &target = k_lens_fit_targets[setup.lens_target];
			float x, y;
			eye_setup_angles(target.yaw, target.pitch, x, y);
			eye_setup_cross(panel, x, y, 2.0f, cyan);
			text(0.72f, 0.007f, "HOLD YOUR GAZE ON THE CROSS", white);
			if (setup.compensate_lens_gaze) {
				snprintf(label, sizeof(label), "TARGET %zu / %zu", setup.lens_target + 1,
				         k_lens_fit_targets.size());
				text(0.62f, 0.006f, label, muted);
			}
			text(-0.70f, 0.006f, "KEEP THE HEADSET AND DIAL STILL", muted);
			if (!gaze_valid || live.fit.valid_eyes != 3) {
				text(-0.81f, 0.006f, "WAITING FOR BOTH EYES", amber);
			}
			const float fill = (float)setup.lens_samples.size() / 10;
			if (fill > 0) {
				add_world_box(panel, x, y - 0.045f, 2.0f, make_float3(0.15f * fill, 0.008f, 0.004f),
				              green);
			}
			capture_lens_target(setup, now, live,
			                    gaze_valid && std::isfinite(live.yaw) && std::isfinite(live.pitch));
		} else {
			const bool lens_changed = setup.lens_compensation && live.fit.lens_spacing_mm > 0 &&
			                          std::abs(live.fit.lens_spacing_mm -
			                                   setup.lens_compensation->centre.fit.lens_spacing_mm) > 2.0f;
			const bool compensated = setup.lens_compensation && !lens_changed && gaze_valid &&
			                         setup.lens_compensation->covers(live.yaw, live.pitch);
			if (compensated) {
				// Match the lens reading's 20 Hz smoothing to limit lag during a glance.
				if (setup.lens_live_gaze_at == 0) {
					setup.lens_live_yaw = live.yaw;
					setup.lens_live_pitch = live.pitch;
					setup.lens_live_gaze_at = now;
				} else if (now - setup.lens_live_gaze_at >= 50000000) {
					setup.lens_live_yaw += 0.4f * (live.yaw - setup.lens_live_yaw);
					setup.lens_live_pitch += 0.4f * (live.pitch - setup.lens_live_pitch);
					setup.lens_live_gaze_at = now;
				}
				live.yaw = setup.lens_live_yaw;
				live.pitch = setup.lens_live_pitch;
				setup.fit_reading = setup.lens_compensation->adjust(live);
				progress = "ipd_live";
			} else if (setup.held_lens_fit) {
				setup.lens_live_gaze_at = 0;
				setup.fit_reading = *setup.held_lens_fit;
				progress = setup.lens_compensation ? "ipd_range" : "ipd_held";
			} else {
				progress = "ipd";
			}
			const auto &reading = setup.fit_reading;
			if (compensated) {
				text(0.36f, 0.008f, "LIVE GAZE COMPENSATED FIT", white);
				text(0.24f, 0.006f, "LOOK AROUND THE CENTRE", muted);
			} else if (setup.held_lens_fit) {
				text(0.43f, 0.008f, "CENTRE READING HELD", white);
				const char *hint = lens_changed              ? "DIAL CHANGED / TRIGGER TO RECHECK"
				                   : setup.lens_compensation ? "LOOK NEAR CENTRE FOR LIVE FIT"
				                                             : "LOOK AROUND TO REVIEW";
				text(0.28f, 0.006f, hint, cyan);
			} else {
				text(0.43f, 0.008f, "LENS FIT", white);
				text(0.28f, 0.006f,
				     setup.compensate_lens_gaze ? "TRIGGER TO LEARN GAZE MOVEMENT"
				                                : "LOOK AT CROSS THEN PULL TRIGGER",
				     cyan);
				eye_setup_cross(panel, 0, 0, 2.0f, white);
			}
			if (reading.available) {
				draw_eye_centring(panel, reading, 0, -0.30f, muted, green, amber);
				draw_eye_centring(panel, reading, 1, 0.30f, muted, green, amber);
			} else {
				text(-0.16f, 0.0055f, "PER EYE MEASUREMENTS UNAVAILABLE", amber);
			}
			if (setup.lens_capture_retry) {
				text(-0.27f, 0.006f, "UNSTABLE READING / TRY AGAIN", amber);
			}
			const float mm = eye_setup_lens_spacing(app);
			if (mm > 0) {
				snprintf(label, sizeof(label), "%.1f MM LENS SPACING", mm);
				text(-0.34f, 0.008f, label, cyan);
			}
			text(-0.51f, 0.006f, setup.held_lens_fit ? "TRIGGER RECHECK / OPTIONS CLOSE" : "OPTIONS CLOSE",
			     muted);
		}
	} else if (setup.mode == eye_setup_mode::verify) {
		progress = "verify";
		float yaw, pitch;
		const bool valid = locate_gaze_relative_to_view(app, now, &yaw, &pitch, true);
		text(0.66f, 0.008f, "CHECK GAZE", white);
		for (const auto &target : k_gaze_calibration_targets) {
			float x, y;
			eye_setup_angles(target.yaw_deg, target.pitch_deg, x, y);
			eye_setup_cross(panel, x, y, 2.0f, muted);
		}
		if (valid && std::abs(yaw) < 30 && std::abs(pitch) < 22) {
			float x, y;
			eye_setup_angles(yaw, pitch, x, y);
			add_world_box(panel, x, y, 1.99f, make_float3(0.022f, 0.022f, 0.004f), green);
		}
		text(-0.68f, 0.006f, valid ? "GREEN MARKER FOLLOWS YOUR EYES" : "WAITING FOR EYE TRACKING",
		     valid ? green : amber);
		text(-0.79f, 0.006f, "RIGHT TRIGGER DONE / OPTIONS CLOSE", muted);
		setup.done = advance;
	} else if (setup.phase == eye_setup_phase::ready || setup.phase == eye_setup_phase::retry) {
		const bool retry = setup.phase == eye_setup_phase::retry;
		float gaze_yaw, gaze_pitch;
		const bool tracking = locate_gaze_relative_to_view(app, now, &gaze_yaw, &gaze_pitch, true);
		progress = tracking ? (retry ? "retry" : "ready") : "tracking";
		text(0.25f, 0.008f, "GAZE CALIBRATION", white);
		text(0.10f, 0.006f, retry ? "ADJUST THE FIT AND TRY AGAIN" : "FOLLOW EACH TARGET WITH YOUR EYES",
		     retry ? amber : white);
		text(0.01f, 0.006f, "KEEP YOUR HEAD COMFORTABLY STILL", muted);
		text(-0.16f, 0.006f, tracking ? "RIGHT TRIGGER START / OPTIONS CLOSE" : "WAITING FOR EYE TRACKING",
		     tracking ? cyan : amber);
		if (advance && tracking && now - setup.first_frame >= 1200000000) {
			cal = {};
			read_existing_gaze_calibration(cal);
			setup.retries = 0;
			setup.phase = eye_setup_phase::sampling;
		}
	} else if (setup.phase == eye_setup_phase::sampling) {
		progress = setup.retries > 0 ? "repeat" : "sampling";
		if (cal.target_started == 0) {
			cal.target_started = now;
			cal.current_yaw_samples.clear();
			cal.current_pitch_samples.clear();
			setup.last_sample = 0;
		}
		const auto &target = k_gaze_calibration_targets[cal.target_index];
		const XrDuration elapsed = now - cal.target_started;
		constexpr XrDuration settling = 800000000, capture = 1250000000;
		const bool collecting = elapsed >= settling;
		float yaw, pitch;
		if (collecting && now - setup.last_sample >= 17000000 &&
		    locate_gaze_relative_to_view(app, now, &yaw, &pitch, true) && std::isfinite(yaw) &&
		    std::isfinite(pitch)) {
			cal.current_yaw_samples.push_back(yaw);
			cal.current_pitch_samples.push_back(pitch);
			setup.last_sample = now;
		}
		float x, y;
		eye_setup_angles(target.yaw_deg, target.pitch_deg, x, y);
		eye_setup_cross(panel, x, y, 2.0f, collecting ? green : cyan);
		const size_t samples = cal.current_yaw_samples.size();
		const float fill = std::min(1.0f, (float)samples / 25);
		if (fill > 0.0f) {
			add_world_box(panel, x - 0.07f * (1.0f - fill), y - 0.04f, 2.0f,
			              make_float3(0.14f * fill, 0.005f, 0.004f), green);
		}
		snprintf(label, sizeof(label), "TARGET %zu / %zu", cal.target_index + 1,
		         k_gaze_calibration_targets.size());
		text(0.69f, 0.007f, label, white);
		if (setup.retries > 0) {
			text(-0.69f, 0.006f, "HOLD YOUR GAZE ON THE TARGET", amber);
		}
		if (elapsed >= settling + capture) {
			cal.target_started = 0;
			if (!eye_setup_stable(cal.current_yaw_samples) ||
			    !eye_setup_stable(cal.current_pitch_samples)) {
				if (++setup.retries == 4) {
					setup.phase = eye_setup_phase::retry;
				}
			} else {
				cal.measured_yaw.push_back(median_sample(cal.current_yaw_samples));
				cal.measured_pitch.push_back(median_sample(cal.current_pitch_samples));
				setup.retries = 0;
				if (++cal.target_index == k_gaze_calibration_targets.size()) {
					const bool good_fit =
					    solve_gaze_calibration(cal, setup.fit) &&
					    std::hypot(setup.fit.yaw_rms, setup.fit.pitch_rms) <= 3.0f;
					setup.phase = good_fit ? eye_setup_phase::review : eye_setup_phase::retry;
				}
			}
		}
	} else {
		progress = "review";
		text(0.24f, 0.008f, "READY TO SAVE", green);
		snprintf(label, sizeof(label), "TARGET FIT %.1f DEGREES RMS",
		         std::hypot(setup.fit.yaw_rms, setup.fit.pitch_rms));
		text(0.09f, 0.007f, label, white);
		text(-0.09f, 0.006f, "RIGHT TRIGGER SAVE / OPTIONS CLOSE", muted);
		if (advance) {
			if (!eye_setup_same_prior(cal)) {
				fatal("The gaze correction changed during setup. Run the calibration again.");
			}
			const auto &fit = setup.fit;
			if (!write_gaze_calibration(fit.yaw_gain, fit.yaw_offset, fit.pitch_gain, fit.pitch_offset)) {
				fatal("Could not save the gaze calibration.");
			}
			setup.saved = true;
		}
	}
	if (setup.last_report == 0 || now - setup.last_report >= 250000000) {
		report_eye_setup(app, progress);
		setup.last_report = now;
	}
	app.frame_instances.swap(panel.world_instances);
	app.exit_requested = setup.saved || setup.done;
}
