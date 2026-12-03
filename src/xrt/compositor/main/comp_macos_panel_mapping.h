// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0

#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdio.h>

// Keep this layout in sync with PanelMapping in the Metal shader.
struct macos_panel_mapping
{
	float black_nits;
	float peak_nits;
	float gamma;
	float paper_white_nits;
	float source_peak_nits;
};

static inline bool
macos_panel_mapping_load(const char *path, struct macos_panel_mapping *mapping)
{
	FILE *file = fopen(path, "r");
	if (file == NULL) {
		return false;
	}

	struct macos_panel_mapping parsed = {0};
	int fields = fscanf(file, " black_nits %f peak_nits %f gamma %f paper_white_nits %f source_peak_nits %f",
	                    &parsed.black_nits, &parsed.peak_nits, &parsed.gamma, &parsed.paper_white_nits,
	                    &parsed.source_peak_nits);
	char extra = 0;
	bool clean_end = fscanf(file, " %c", &extra) == EOF && !ferror(file);
	fclose(file);

	if (fields != 5 || !clean_end || !isfinite(parsed.black_nits) || !isfinite(parsed.peak_nits) ||
	    !isfinite(parsed.gamma) || !isfinite(parsed.paper_white_nits) || !isfinite(parsed.source_peak_nits) ||
	    parsed.black_nits < 0 || parsed.black_nits >= parsed.paper_white_nits ||
	    parsed.paper_white_nits >= parsed.peak_nits || parsed.peak_nits > 10000 || parsed.gamma < 0.1f ||
	    parsed.gamma > 10 || parsed.source_peak_nits < parsed.peak_nits || parsed.source_peak_nits > 10000) {
		return false;
	}
	*mapping = parsed;
	return true;
}

// Input is display-linear Rec.709/sRGB relative to paper white. Output is the code value of the measured,
// sRGB-tagged SDR drawable. The measurement includes the display path's transfer function.
#define MACOS_PANEL_MAPPING_METAL                                                                                     \
	"struct PanelMapping { float black_nits, peak_nits, gamma, paper_white_nits, source_peak_nits; };\n"           \
	"float3 panel_code(float3 rgb, constant PanelMapping &p) {\n"                                               \
	"  rgb = max(rgb, 0.0f);\n"                                                                                 \
	"  float y = dot(rgb, float3(0.2126, 0.7152, 0.0722));\n"                                                      \
	"  if (y <= 0.0f) return float3(0.0f);\n"                                                                   \
	"  float nits = y * p.paper_white_nits;\n"                                                                  \
	"  float headroom = p.peak_nits - p.paper_white_nits;\n"                                                     \
	"  float source_headroom = p.source_peak_nits - p.paper_white_nits;\n"                                       \
	"  if (nits > p.paper_white_nits) {\n"                                                                       \
	"    float over = min(nits - p.paper_white_nits, source_headroom);\n"                                       \
	"    float shoulder = (1.0f - headroom / source_headroom) / headroom;\n"                                      \
	"    nits = p.paper_white_nits + over / (1.0f + shoulder * over);\n"                                         \
	"  }\n"                                                                                                    \
	"  float effective = saturate((nits - p.black_nits) / (p.peak_nits - p.black_nits));\n"                       \
	"  float3 panel_linear = rgb * (effective / y);\n"                                                          \
	"  float highest = max(panel_linear.r, max(panel_linear.g, panel_linear.b));\n"                             \
	"  if (highest > 1.0f) {\n"                                                                                \
	"    panel_linear = mix(float3(effective), panel_linear, (1.0f - effective) / (highest - effective));\n"     \
	"  }\n"                                                                                                    \
	"  return pow(saturate(panel_linear), float3(1.0f / p.gamma));\n"                                            \
	"}\n"

static const char macos_panel_mapping_shader[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n" MACOS_PANEL_MAPPING_METAL
    "vertex float4 panel_vertex(uint id [[vertex_id]]) {\n"
    "  float2 uv = float2((id << 1) & 2, id & 2);\n"
    "  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n"
    "fragment float4 panel_fragment(float4 position [[position]], texture2d<float> image [[texture(0)]],\n"
    "                              constant PanelMapping &mapping [[buffer(0)]]) {\n"
    "  return float4(panel_code(image.read(uint2(position.xy)).rgb, mapping), 1.0f);\n"
    "}\n";
