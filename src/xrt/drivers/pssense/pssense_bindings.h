// Copyright 2023, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Interaction profiles that PlayStation Sense controllers can stand in for.
 *
 * Shared with the remote driver, so that simulated Sense controllers are bound just like real ones.
 *
 * @ingroup drv_pssense
 */

#pragma once

#include "xrt/xrt_defines.h"
#include "xrt/xrt_device.h"

#include "util/u_misc.h"


static struct xrt_binding_input_pair touch_inputs_pssense[] = {
    {XRT_INPUT_TOUCH_X_CLICK, XRT_INPUT_PSSENSE_SQUARE_CLICK},
    {XRT_INPUT_TOUCH_X_TOUCH, XRT_INPUT_PSSENSE_SQUARE_TOUCH},
    {XRT_INPUT_TOUCH_Y_CLICK, XRT_INPUT_PSSENSE_TRIANGLE_CLICK},
    {XRT_INPUT_TOUCH_Y_TOUCH, XRT_INPUT_PSSENSE_TRIANGLE_TOUCH},
    {XRT_INPUT_TOUCH_MENU_CLICK, XRT_INPUT_PSSENSE_PS_CLICK},
    {XRT_INPUT_TOUCH_A_CLICK, XRT_INPUT_PSSENSE_CROSS_CLICK},
    {XRT_INPUT_TOUCH_A_TOUCH, XRT_INPUT_PSSENSE_CROSS_TOUCH},
    {XRT_INPUT_TOUCH_B_CLICK, XRT_INPUT_PSSENSE_CIRCLE_CLICK},
    {XRT_INPUT_TOUCH_B_TOUCH, XRT_INPUT_PSSENSE_CIRCLE_TOUCH},
    {XRT_INPUT_TOUCH_SYSTEM_CLICK, XRT_INPUT_PSSENSE_PS_CLICK},
    {XRT_INPUT_TOUCH_SQUEEZE_VALUE, XRT_INPUT_PSSENSE_SQUEEZE_CLICK},
    {XRT_INPUT_TOUCH_TRIGGER_TOUCH, XRT_INPUT_PSSENSE_TRIGGER_TOUCH},
    {XRT_INPUT_TOUCH_TRIGGER_VALUE, XRT_INPUT_PSSENSE_TRIGGER_VALUE},
    {XRT_INPUT_TOUCH_THUMBSTICK_CLICK, XRT_INPUT_PSSENSE_THUMBSTICK_CLICK},
    {XRT_INPUT_TOUCH_THUMBSTICK_TOUCH, XRT_INPUT_PSSENSE_THUMBSTICK_TOUCH},
    {XRT_INPUT_TOUCH_THUMBSTICK, XRT_INPUT_PSSENSE_THUMBSTICK},
    {XRT_INPUT_TOUCH_GRIP_POSE, XRT_INPUT_PSSENSE_GRIP_POSE},
    {XRT_INPUT_TOUCH_AIM_POSE, XRT_INPUT_PSSENSE_AIM_POSE},
    {XRT_INPUT_TOUCH_TRIGGER_PROXIMITY, XRT_INPUT_PSSENSE_TRIGGER_PROXIMITY},
};

static struct xrt_binding_output_pair touch_outputs_pssense[] = {
    {XRT_OUTPUT_NAME_TOUCH_HAPTIC, XRT_OUTPUT_NAME_PSSENSE_VIBRATION},
};

static struct xrt_binding_input_pair simple_inputs_pssense[] = {
    {XRT_INPUT_SIMPLE_SELECT_CLICK, XRT_INPUT_PSSENSE_TRIGGER_VALUE},
    {XRT_INPUT_SIMPLE_MENU_CLICK, XRT_INPUT_PSSENSE_OPTIONS_CLICK},
    {XRT_INPUT_SIMPLE_GRIP_POSE, XRT_INPUT_PSSENSE_GRIP_POSE},
    {XRT_INPUT_SIMPLE_AIM_POSE, XRT_INPUT_PSSENSE_AIM_POSE},
};

static struct xrt_binding_output_pair simple_outputs_pssense[] = {
    {XRT_OUTPUT_NAME_SIMPLE_VIBRATION, XRT_OUTPUT_NAME_PSSENSE_VIBRATION},
};

static struct xrt_binding_input_pair index_inputs_pssense_left[] = {
    {XRT_INPUT_INDEX_SYSTEM_CLICK, XRT_INPUT_PSSENSE_PS_CLICK},
    {XRT_INPUT_INDEX_A_CLICK, XRT_INPUT_PSSENSE_SQUARE_CLICK},
    {XRT_INPUT_INDEX_A_TOUCH, XRT_INPUT_PSSENSE_SQUARE_TOUCH},
    {XRT_INPUT_INDEX_B_CLICK, XRT_INPUT_PSSENSE_TRIANGLE_CLICK},
    {XRT_INPUT_INDEX_B_TOUCH, XRT_INPUT_PSSENSE_TRIANGLE_TOUCH},
    {XRT_INPUT_INDEX_SQUEEZE_VALUE, XRT_INPUT_PSSENSE_SQUEEZE_PROXIMITY_FLOAT},
    {XRT_INPUT_INDEX_SQUEEZE_FORCE, XRT_INPUT_PSSENSE_SQUEEZE_PROXIMITY_FLOAT},
    {XRT_INPUT_INDEX_TRIGGER_CLICK, XRT_INPUT_PSSENSE_TRIGGER_CLICK},
    {XRT_INPUT_INDEX_TRIGGER_TOUCH, XRT_INPUT_PSSENSE_TRIGGER_TOUCH},
    {XRT_INPUT_INDEX_TRIGGER_VALUE, XRT_INPUT_PSSENSE_TRIGGER_VALUE},
    {XRT_INPUT_INDEX_THUMBSTICK, XRT_INPUT_PSSENSE_THUMBSTICK},
    {XRT_INPUT_INDEX_THUMBSTICK_CLICK, XRT_INPUT_PSSENSE_THUMBSTICK_CLICK},
    {XRT_INPUT_INDEX_THUMBSTICK_TOUCH, XRT_INPUT_PSSENSE_THUMBSTICK_TOUCH},
    {XRT_INPUT_INDEX_GRIP_POSE, XRT_INPUT_PSSENSE_GRIP_POSE},
    {XRT_INPUT_INDEX_AIM_POSE, XRT_INPUT_PSSENSE_AIM_POSE},
};

static struct xrt_binding_input_pair index_inputs_pssense_right[] = {
    {XRT_INPUT_INDEX_SYSTEM_CLICK, XRT_INPUT_PSSENSE_PS_CLICK},
    {XRT_INPUT_INDEX_A_CLICK, XRT_INPUT_PSSENSE_CROSS_CLICK},
    {XRT_INPUT_INDEX_A_TOUCH, XRT_INPUT_PSSENSE_CROSS_TOUCH},
    {XRT_INPUT_INDEX_B_CLICK, XRT_INPUT_PSSENSE_CIRCLE_CLICK},
    {XRT_INPUT_INDEX_B_TOUCH, XRT_INPUT_PSSENSE_CIRCLE_TOUCH},
    {XRT_INPUT_INDEX_SQUEEZE_VALUE, XRT_INPUT_PSSENSE_SQUEEZE_PROXIMITY_FLOAT},
    {XRT_INPUT_INDEX_SQUEEZE_FORCE, XRT_INPUT_PSSENSE_SQUEEZE_PROXIMITY_FLOAT},
    {XRT_INPUT_INDEX_TRIGGER_CLICK, XRT_INPUT_PSSENSE_TRIGGER_CLICK},
    {XRT_INPUT_INDEX_TRIGGER_TOUCH, XRT_INPUT_PSSENSE_TRIGGER_TOUCH},
    {XRT_INPUT_INDEX_TRIGGER_VALUE, XRT_INPUT_PSSENSE_TRIGGER_VALUE},
    {XRT_INPUT_INDEX_THUMBSTICK, XRT_INPUT_PSSENSE_THUMBSTICK},
    {XRT_INPUT_INDEX_THUMBSTICK_CLICK, XRT_INPUT_PSSENSE_THUMBSTICK_CLICK},
    {XRT_INPUT_INDEX_THUMBSTICK_TOUCH, XRT_INPUT_PSSENSE_THUMBSTICK_TOUCH},
    {XRT_INPUT_INDEX_GRIP_POSE, XRT_INPUT_PSSENSE_GRIP_POSE},
    {XRT_INPUT_INDEX_AIM_POSE, XRT_INPUT_PSSENSE_AIM_POSE},
};

static struct xrt_binding_output_pair index_outputs_pssense[] = {
    {XRT_OUTPUT_NAME_INDEX_HAPTIC, XRT_OUTPUT_NAME_PSSENSE_VIBRATION},
};

static struct xrt_binding_profile binding_profiles_pssense_left[] = {
    {
        .name = XRT_DEVICE_TOUCH_CONTROLLER,
        .inputs = touch_inputs_pssense,
        .input_count = ARRAY_SIZE(touch_inputs_pssense),
        .outputs = touch_outputs_pssense,
        .output_count = ARRAY_SIZE(touch_outputs_pssense),
    },
    {
        .name = XRT_DEVICE_SIMPLE_CONTROLLER,
        .inputs = simple_inputs_pssense,
        .input_count = ARRAY_SIZE(simple_inputs_pssense),
        .outputs = simple_outputs_pssense,
        .output_count = ARRAY_SIZE(simple_outputs_pssense),
    },
    {
        .name = XRT_DEVICE_INDEX_CONTROLLER,
        .inputs = index_inputs_pssense_left,
        .input_count = ARRAY_SIZE(index_inputs_pssense_left),
        .outputs = index_outputs_pssense,
        .output_count = ARRAY_SIZE(index_outputs_pssense),
    },
};

static struct xrt_binding_profile binding_profiles_pssense_right[] = {
    {
        .name = XRT_DEVICE_TOUCH_CONTROLLER,
        .inputs = touch_inputs_pssense,
        .input_count = ARRAY_SIZE(touch_inputs_pssense),
        .outputs = touch_outputs_pssense,
        .output_count = ARRAY_SIZE(touch_outputs_pssense),
    },
    {
        .name = XRT_DEVICE_SIMPLE_CONTROLLER,
        .inputs = simple_inputs_pssense,
        .input_count = ARRAY_SIZE(simple_inputs_pssense),
        .outputs = simple_outputs_pssense,
        .output_count = ARRAY_SIZE(simple_outputs_pssense),
    },
    {
        .name = XRT_DEVICE_INDEX_CONTROLLER,
        .inputs = index_inputs_pssense_right,
        .input_count = ARRAY_SIZE(index_inputs_pssense_right),
        .outputs = index_outputs_pssense,
        .output_count = ARRAY_SIZE(index_outputs_pssense),
    },
};

//! The Valve Index profile is last in each list and is only offered on request.
#define PSSENSE_OPTIONAL_BINDING_PROFILE_COUNT 1
