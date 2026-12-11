// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#version 450

layout(set = 0, binding = 0) uniform sampler2D sourceColor;

layout(push_constant) uniform WarpPush
{
	mat4 sourceToTarget;
	vec4 sourceFov;
	vec4 targetFov;
	vec4 colorRect;
	vec4 grid;
}
u;

layout(location = 0) in vec2 inSourceUV;
layout(location = 1) flat in vec4 inUvBounds;
layout(location = 2) flat in uint inSides;

layout(location = 0) out vec4 outColor;

void
main()
{
	vec2 texSize = vec2(textureSize(sourceColor, 0)) * abs(u.colorRect.zw);
	vec2 inset = 0.5 / max(texSize, vec2(1.0));
	vec2 lo = inUvBounds.xy + vec2((inSides & 1u) == 0u ? inset.x : 0.0, (inSides & 4u) == 0u ? inset.y : 0.0);
	vec2 hi = inUvBounds.zw - vec2((inSides & 2u) == 0u ? inset.x : 0.0, (inSides & 8u) == 0u ? inset.y : 0.0);
	vec2 uv = clamp(inSourceUV, lo, hi);
	vec2 suv = u.colorRect.xy + uv * u.colorRect.zw;
	outColor = vec4(textureLod(sourceColor, suv, 0.0).rgb, 1.0);
}
