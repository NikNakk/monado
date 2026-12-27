// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#version 450

// Forward-warps the torn adaptive depth mesh into the target perspective view
// with reversed-Z depth (infinite far plane at z = 0).

layout(set = 0, binding = 1, rgba32f) uniform readonly image2D corners;
layout(set = 0, binding = 2, r8ui) uniform readonly uimage2D sidesImg;
layout(set = 0, binding = 3, std430) readonly buffer DrawList
{
	uint entries[];
}
drawList;
layout(set = 0, binding = 4) uniform sampler2D motionField;

struct CameraMotion
{
	vec4 shift; // xyz: current to previous position, w: 0 none, 1 whole view moved, 2 unclear
	vec4 turn;
};
layout(set = 0, binding = 5, std430) readonly buffer Camera { CameraMotion camera; };

layout(push_constant) uniform WarpPush
{
	mat4 sourceToTarget;
	vec4 sourceFov;  // L, R, D, U (tangents)
	vec4 targetFov;  // L, R, D, U (tangents)
	vec4 colorRect;  // xy: offset, zw: scale (supports sub-rect and flip_y)
	vec4 grid;       // x: meshW, y: meshH, z: nearZ, w: extrapolateScale (>0 primary ASW, <0 the same for the opposite eye, which skips moving objects)
}
u;

layout(location = 0) out vec2 outSourceUV;
layout(location = 1) flat out vec4 outUvBounds;
layout(location = 2) flat out uint outSides;

// Rotates v about the direction of turn, by its length in radians.
vec3
turned(vec3 turn, vec3 v)
{
	float a2 = dot(turn, turn);
	float a = sqrt(a2);
	float s = a > 1e-3 ? sin(a) / a : 1.0 - a2 / 6.0;
	float c = a > 1e-3 ? (1.0 - cos(a)) / a2 : 0.5;
	return v + s * cross(turn, v) + c * cross(turn, cross(turn, v));
}

void
main()
{
	int w = int(u.grid.x);
	int h = int(u.grid.y);
	uint entry = drawList.entries[gl_InstanceIndex];
	uint texel = entry & 0x0FFFFFFFu;
	int level = int(entry >> 28);
	int span = 1 << level;
	int i = int(texel % uint(w));
	int j = int(texel / uint(w));

	vec4 cd = imageLoad(corners, ivec2(i, j));
	if (level > 0) {
		cd.y = imageLoad(corners, ivec2(i + span - 1, j)).y;
		cd.z = imageLoad(corners, ivec2(i, j + span - 1)).z;
		cd.w = imageLoad(corners, ivec2(i + span - 1, j + span - 1)).w;
	}

	int vid = gl_VertexIndex & 3;
	vec2 corner = vec2(float(vid & 1), float(vid >> 1));
	float id = cd[vid];
	vec2 offset = corner * float(span);

	if (level > 0) {
		// Extend merged quads by 0.25 texels along their own plane to prevent T-junction hairlines.
		float alongX = cd[vid] - cd[vid ^ 1];
		float alongY = cd[vid] - cd[vid ^ 2];
		id = max(id + (0.25 / float(span)) * (alongX + alongY), 0.0);
		offset += (corner * 2.0 - 1.0) * 0.25;
	}

	vec2 uv = (vec2(float(i), float(j)) + offset) / u.grid.xy;
	vec2 rayUV = uv;
	if (u.grid.w > 0.0) {
		// Adjacent quads must displace their shared vertex identically. Sample
		// before the T-junction overlap, which belongs only to raster coverage.
		vec2 node = vec2(i, j) + corner * float(span);
		vec4 mv = textureLod(motionField, node / u.grid.xy, 0.0);
		rayUV += mv.xy * (u.grid.w * mv.z);
	} else if (u.grid.w < 0.0) {
		// Reject whole opposite-eye quads, never individual vertices.
		vec2 quadCenterUV = (vec2(float(i), float(j)) + 0.5 * float(span)) / u.grid.xy;
		vec4 mv = textureLod(motionField, quadCenterUV, 0.0);
		if (mv.w > 0.5) {
			gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
			outSourceUV = uv;
			outSides = 0u;
			outUvBounds = vec4(0.0);
			return;
		}
	}
	vec3 ray = vec3(mix(u.sourceFov.x, u.sourceFov.y, rayUV.x), mix(u.sourceFov.w, u.sourceFov.z, rayUV.y), -1.0);
	if (u.grid.w != 0.0 && camera.shift.w == 1.0 && texelFetch(motionField, ivec2(i, j), 0).w >= 0.0) {
		// Carry the movement of the whole view on. The estimate leads back to the previous frame.
		float ahead = -abs(u.grid.w);
		ray = turned(ahead * camera.turn.xyz, ray + ahead * camera.shift.xyz * id);
	}
	vec4 point = u.sourceToTarget * vec4(ray, id);
	float z = -point.z;
	vec4 f = u.targetFov;
	gl_Position = vec4((2.0 * point.x - (f.y + f.x) * z) / (f.y - f.x), ((f.w + f.z) * z - 2.0 * point.y) / (f.w - f.z),
	                   u.grid.z * point.w, z);

	uint s = (level > 0) ? 15u : imageLoad(sidesImg, ivec2(i, j)).r;
	vec2 stepUV = 1.0 / u.grid.xy;
	vec2 lo = vec2(float(i), float(j)) * stepUV;
	vec2 hi = lo + float(span) * stepUV;
	outSourceUV = uv;
	outSides = s;
	outUvBounds = vec4(lo - vec2((s & 1u) != 0u ? stepUV.x : 0.0, (s & 4u) != 0u ? stepUV.y : 0.0),
	                   hi + vec2((s & 2u) != 0u ? stepUV.x : 0.0, (s & 8u) != 0u ? stepUV.y : 0.0));
}
