// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#version 450

// O(1) stencil-masked background fill for pixels uncovered by both primary and
// opposite-eye depth meshes. Walks a 6-level farthest-depth mip pyramid and
// blends the farthest valid background donors in the finest populated 2x2 cell,
// preventing foreground objects from ever being duplicated into disocclusions.

layout(set = 0, binding = 0) uniform sampler2D pyr0;
layout(set = 0, binding = 1) uniform sampler2D pyr1;
layout(set = 0, binding = 2) uniform sampler2D pyr2;
layout(set = 0, binding = 3) uniform sampler2D pyr3;
layout(set = 0, binding = 4) uniform sampler2D pyr4;
layout(set = 0, binding = 5) uniform sampler2D pyr5;

layout(location = 0) out vec4 outColor;

#define SAMPLE_PYR_LEVEL(PYR, COORD, FOUND, RESULT)                                                                    \
	if (!(FOUND)) {                                                                                                \
		ivec2 sz = textureSize((PYR), 0);                                                                      \
		vec2 f = (COORD) - vec2(0.5);                                                                          \
		ivec2 p0 = ivec2(floor(f));                                                                            \
		vec2 w = fract(f);                                                                                     \
		vec4 s00 = texelFetch((PYR), clamp(p0 + ivec2(0, 0), ivec2(0), sz - ivec2(1)), 0);                     \
		vec4 s10 = texelFetch((PYR), clamp(p0 + ivec2(1, 0), ivec2(0), sz - ivec2(1)), 0);                     \
		vec4 s01 = texelFetch((PYR), clamp(p0 + ivec2(0, 1), ivec2(0), sz - ivec2(1)), 0);                     \
		vec4 s11 = texelFetch((PYR), clamp(p0 + ivec2(1, 1), ivec2(0), sz - ivec2(1)), 0);                     \
		float farthest = 1e30;                                                                                 \
		if (s00.a >= 0.0) farthest = min(farthest, s00.a);                                                     \
		if (s10.a >= 0.0) farthest = min(farthest, s10.a);                                                     \
		if (s01.a >= 0.0) farthest = min(farthest, s01.a);                                                     \
		if (s11.a >= 0.0) farthest = min(farthest, s11.a);                                                     \
		if (farthest < 1e20) {                                                                                 \
			float lim = farthest * 1.05 + 1e-4;                                                            \
			vec3 acc = vec3(0.0);                                                                          \
			float wsum = 0.0;                                                                              \
			float w00 = (1.0 - w.x) * (1.0 - w.y);                                                         \
			float w10 = w.x * (1.0 - w.y);                                                                 \
			float w01 = (1.0 - w.x) * w.y;                                                                 \
			float w11 = w.x * w.y;                                                                         \
			if (s00.a >= 0.0 && s00.a <= lim) { acc += s00.rgb * w00; wsum += w00; }                       \
			if (s10.a >= 0.0 && s10.a <= lim) { acc += s10.rgb * w10; wsum += w10; }                       \
			if (s01.a >= 0.0 && s01.a <= lim) { acc += s01.rgb * w01; wsum += w01; }                       \
			if (s11.a >= 0.0 && s11.a <= lim) { acc += s11.rgb * w11; wsum += w11; }                       \
			if (wsum > 0.0) {                                                                              \
				(RESULT) = vec4(acc / wsum, 1.0);                                                      \
				(FOUND) = true;                                                                        \
			}                                                                                              \
		}                                                                                                      \
	}

void
main()
{
	vec2 fc = gl_FragCoord.xy;
	bool found = false;
	vec4 result = vec4(0.0);

	SAMPLE_PYR_LEVEL(pyr0, fc * 0.5, found, result)
	SAMPLE_PYR_LEVEL(pyr1, fc * 0.25, found, result)
	SAMPLE_PYR_LEVEL(pyr2, fc * 0.125, found, result)
	SAMPLE_PYR_LEVEL(pyr3, fc * 0.0625, found, result)
	SAMPLE_PYR_LEVEL(pyr4, fc * 0.03125, found, result)
	SAMPLE_PYR_LEVEL(pyr5, fc * 0.015625, found, result)

	outColor = result;
}
