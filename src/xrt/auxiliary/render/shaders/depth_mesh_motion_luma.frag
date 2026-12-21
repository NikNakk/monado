// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#version 450

// Rasterizes the previous frame's adaptive depth mesh into the current frame's pose,
// outputting (reprojected luma, valid=1.0) so static 6DoF camera motion cancels out.

layout(set = 0, binding = 0) uniform sampler2D prevLuma;

layout(push_constant) uniform WarpPush
{
	mat4 sourceToTarget;
	vec4 sourceFov;
	vec4 targetFov;
	vec4 colorRect; // xy: offset, zw: scale
	vec4 grid;      // x: meshW, y: meshH, z: nearZ, w: 0
}
u;

layout(location = 0) in vec2 inSourceUV;
layout(location = 1) flat in vec4 inUvBounds;
layout(location = 2) flat in uint inSides;

layout(location = 0) out vec2 outLumaValid;

void
main()
{
	vec2 inset = 0.5 / vec2(textureSize(prevLuma, 0));
	vec2 lo = inUvBounds.xy + vec2((inSides & 1u) == 0u ? inset.x : 0.0, (inSides & 4u) == 0u ? inset.y : 0.0);
	vec2 hi = inUvBounds.zw - vec2((inSides & 2u) == 0u ? inset.x : 0.0, (inSides & 8u) == 0u ? inset.y : 0.0);
	vec2 uv = clamp(inSourceUV, lo, hi);
	float luma = texture(prevLuma, uv).r;
	outLumaValid = vec2(luma, 1.0);
}
