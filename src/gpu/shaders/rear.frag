#version 450
#extension GL_GOOGLE_include_directive : require
// The rear plane every frame starts from, as gpu3d.c's renderBand clears it: the clear color, alpha,
// fog flag, depth and ID, or with DISP3DCNT bit 14 the bitmap in texture slots 2 and 3, scrolled by
// CLRIMAGE_OFFSET, with the clear ID. The depth goes into the depth target too, for the polygons that
// draw without reading the target (gpu.c's opaque runs).

#include "ds.glsl"

// The bitmap's color words, and its depth words above them (color | depth << 16).
layout(set = 0, binding = 1) uniform usampler2D bitmap;
layout(push_constant) uniform Constants {
	uint clearColor;
	// CLEAR_DEPTH as the depth buffer has it (gpu3d.c's rearDepth)
	uint rearDepth;
	uint clearOffset;
	uint disp3dcnt;
	int scale;
} k;

layout(location = 0) out uvec4 o;

void main() {
	uint cc = k.clearColor;
	uint id = ((cc >> 24) & 63u) << 24;
	if ((k.disp3dcnt & 0x4000u) == 0u) {
		uint fog = (cc & 0x8000u) != 0u ? F_FOG : 0u;
		o = uvec4(packColor(expandColor(cc), (cc >> 16) & 31u) | fog, k.rearDepth | id, COVERED, 0u);
		gl_FragDepth = depthOf(k.rearDepth);
		return;
	}
	ivec2 at = ivec2(gl_FragCoord.xy) / k.scale;
	ivec2 b = (at + ivec2(int(k.clearOffset & 255u), int((k.clearOffset >> 8) & 255u))) & 255;
	uint w = texelFetch(bitmap, b, 0).x;
	uint c = w & 0xFFFFu, dd = w >> 16, d = dd & 0x7FFFu;
	uint depth = d * 0x200u + ((d + 1u) / 0x8000u) * 0x1FFu;
	uint fog = (dd & 0x8000u) != 0u ? F_FOG : 0u;
	o = uvec4(packColor(expandColor(c), (c & 0x8000u) != 0u ? 31u : 0u) | fog, depth | id, COVERED, 0u);
	gl_FragDepth = depthOf(depth);
}
