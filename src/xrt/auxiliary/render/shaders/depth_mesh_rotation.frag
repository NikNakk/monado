// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#version 450

// Stencil-masked rotation-only fallback for pixels uncovered by both primary
// and opposite-eye depth meshes. Reuses fullscreen.vert (in_uv in [0,1]^2).

layout(set = 0, binding = 0) uniform sampler2D sourceColor;

layout(push_constant) uniform WarpPush
{
	mat4 sourceToTarget; // rotation-only inverse uses transpose(mat3(sourceToTarget))
	vec4 sourceFov;      // L, R, D, U
	vec4 targetFov;      // L, R, D, U
	vec4 colorRect;      // xy: offset, zw: scale
	vec4 grid;           // xy: targetExtent
}
u;

layout(location = 0) out vec4 outColor;

void
main()
{
	vec2 targetUV = gl_FragCoord.xy / u.grid.xy;
	vec3 targetRay =
	    vec3(mix(u.targetFov.x, u.targetFov.y, targetUV.x), mix(u.targetFov.w, u.targetFov.z, targetUV.y), -1.0);
	vec3 sourceRay = transpose(mat3(u.sourceToTarget)) * targetRay;
	if (sourceRay.z >= 0.0) {
		outColor = vec4(0.0);
		return;
	}
	vec2 tangent = sourceRay.xy / -sourceRay.z;
	vec2 uv = (tangent - u.sourceFov.xw) / (u.sourceFov.yz - u.sourceFov.xw);
	if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) {
		outColor = vec4(0.0);
		return;
	}
	vec2 suv = u.colorRect.xy + uv * u.colorRect.zw;
	outColor = vec4(textureLod(sourceColor, suv, 0.0).rgb, 1.0);
}
