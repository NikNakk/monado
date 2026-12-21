// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#version 450

// Color-only ASW 1.0 shader (used when no XR_KHR_composition_layer_depth is submitted):
//   mode == 0 (Pass 0): rotation-only ATW of prevLuma into current pose -> (luma, valid).
//   mode == 1 (Final):  ATW + backward optical-flow extrapolation of color -> RGBA.

layout(set = 0, binding = 0) uniform sampler2D srcTex;
layout(set = 0, binding = 1) uniform sampler2D motionField;

layout(push_constant) uniform AswColorPush
{
	mat4 targetToSourceRot; // 3x3 rotation (in 4x4) from target view space to source view space
	vec4 sourceFov;         // L, R, D, U (tangents)
	vec4 targetFov;         // L, R, D, U (tangents)
	vec4 colorRect;         // xy: offset, zw: scale
	vec4 params;            // x: alpha (extrapolateScale), y: mode (0=lumaValid, 1=color), zw: invViewportSize
}
u;

layout(location = 0) out vec4 outColor;

vec2
projectTargetToSourceUV(vec2 targetUV, out bool valid)
{
	vec3 tRay = vec3(mix(u.targetFov.x, u.targetFov.y, targetUV.x),
	                 mix(u.targetFov.w, u.targetFov.z, targetUV.y), -1.0);
	vec3 sRay = (u.targetToSourceRot * vec4(tRay, 0.0)).xyz;
	if (sRay.z >= -1e-4) {
		valid = false;
		return vec2(0.0);
	}
	vec2 tanXY = sRay.xy / -sRay.z;
	vec2 sUV = vec2((tanXY.x - u.sourceFov.x) / (u.sourceFov.y - u.sourceFov.x),
	                (tanXY.y - u.sourceFov.w) / (u.sourceFov.z - u.sourceFov.w));
	valid = all(greaterThanEqual(sUV, vec2(0.0))) && all(lessThanEqual(sUV, vec2(1.0)));
	return sUV;
}

void
main()
{
	vec2 inUV = gl_FragCoord.xy * u.params.zw;
	bool valid = false;
	vec2 atwUV = projectTargetToSourceUV(inUV, valid);
	if (!valid) {
		outColor = vec4(0.0);
		return;
	}

	if (u.params.y < 0.5) {
		// Pass 0: rotation-aligned previous luma + valid mask.
		float luma = textureLod(srcTex, atwUV, 0.0).r;
		outColor = vec4(luma, 1.0, 0.0, 1.0);
		return;
	}

	// Final color-only ASW 1.0 warp: ATW + dilated backward residual flow lookup.
	float alpha = u.params.x;
	vec2 srcUV = atwUV;
	if (alpha > 0.0) {
		vec3 best = textureLod(motionField, atwUV, 0.0).xyz;
		float bestScore = dot(best.xy, best.xy) * best.z * best.z;
		const vec2 offs[4] = vec2[4](vec2(-0.02, 0.0), vec2(0.02, 0.0), vec2(0.0, -0.02), vec2(0.0, 0.02));
		for (int k = 0; k < 4; ++k) {
			vec3 cand = textureLod(motionField, clamp(atwUV + offs[k], vec2(0.0), vec2(1.0)), 0.0).xyz;
			float sc = dot(cand.xy, cand.xy) * cand.z * cand.z;
			if (sc > bestScore) {
				// Confirm candidate's extrapolated position actually lands near atwUV.
				vec2 backUV = clamp(atwUV - cand.xy * (alpha * cand.z), vec2(0.0), vec2(1.0));
				vec3 verify = textureLod(motionField, backUV, 0.0).xyz;
				if (verify.z > 0.2 && dot(verify.xy, cand.xy) > 0.0) {
					best = verify;
					bestScore = sc;
				}
			}
		}
		srcUV = clamp(atwUV - best.xy * (alpha * best.z), vec2(0.0), vec2(1.0));
	}

	vec2 sampleUV = u.colorRect.xy + srcUV * u.colorRect.zw;
	vec3 rgb = textureLod(srcTex, sampleUV, 0.0).rgb;
	outColor = vec4(rgb, 1.0);
}
