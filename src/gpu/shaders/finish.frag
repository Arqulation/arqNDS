#version 450
#extension GL_GOOGLE_include_directive : require
// The render's pixels as gpu3d.c's renderBand finishes them: edge marking (an opaque polygon's edge next
// to a pixel of another ID further away, or at the screen's edges the rear plane's), then fog by depth.
// They come out as gpu3d.c's frame has them, RGB666 with alpha in bits 24-28: at the console's resolution
// (each pixel the render's at the middle of its block), or at the render's own (span is the scale), for
// the picture.

#include "ds.glsl"

layout(set = 0, binding = 0) uniform usampler2D state;
// The fog's density (0 to 128, as bytes) for each depth >> 9, 256 to a row.
layout(set = 0, binding = 1) uniform sampler2D fog;
layout(push_constant) uniform Constants {
	// EDGE_COLOR's eight colors, two a word
	uvec4 edge;
	uint disp3dcnt;
	uint clearColor;
	uint rearDepth;
	uint fogColor;
	int scale;
	// How many of the target's pixels a console pixel is: 1, or the scale at the render's resolution
	int span;
} k;

layout(location = 0) out uvec4 o;

uvec4 at(ivec2 p) {
	return texelFetch(state, p * k.scale + k.scale / 2, 0);
}

void main() {
	ivec2 p = ivec2(gl_FragCoord.xy);
	uvec4 px = at(p);
	uvec3 c = uvec3(px.x & 63u, (px.x >> 6) & 63u, (px.x >> 12) & 63u);
	uint a = (px.x >> 18) & 31u;
	uint d3 = k.disp3dcnt;
	uint id = (px.y >> 24) & 63u, depth = px.y & 0xFFFFFFu;
	if ((d3 & 0x20u) != 0u && (px.x & F_EDGE) != 0u) {
		const ivec2 steps[4] = ivec2[4](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));
		bool mark = false;
		for (int i = 0; i < 4 && !mark; ++i) {
			ivec2 q = p + steps[i];
			uint nid = (k.clearColor >> 24) & 63u, nd = k.rearDepth;
			if (q.x >= 0 && q.x < 256 * k.span && q.y >= 0 && q.y < 192 * k.span) {
				uint w = at(q).y;
				nid = (w >> 24) & 63u;
				nd = w & 0xFFFFFFu;
			}
			mark = nid != id && depth < nd;
		}
		if (mark) {
			uint e = (k.edge[(id >> 4) & 3u] >> (((id >> 3) & 1u) * 16u)) & 0xFFFFu;
			c = expandColor(e);
		}
	}
	if ((d3 & 0x80u) != 0u && (px.x & F_FOG) != 0u) {
		uint z = depth >> 9;
		uint d = uint(round(texelFetch(fog, ivec2(int(z & 255u), int(z >> 8)), 0).r * 255.0));
		uint inv = 128u - d;
		if ((d3 & 0x40u) == 0u) {
			c = (expandColor(k.fogColor) * d + c * inv) >> 7;
		}
		a = (((k.fogColor >> 16) & 31u) * d + a * inv) >> 7;
	}
	// Anti-aliasing: an opaque polygon's edge pixels mixed with what they covered, by how much of each
	// the polygon covers. Over a transparent pixel the color stays and the coverage becomes the alpha.
	// (x * 2115 >> 16 is x / 31 for x up to 63 * 31, without a division)
	uint cover = (px.z >> 24) & 31u;
	if ((d3 & 0x10u) != 0u && cover < 31u) {
		uint ba = (px.z >> 18) & 31u;
		if (ba == 0u) {
			a = (a * cover * 2115u) >> 16;
		} else {
			uvec3 bc = uvec3(px.z & 63u, (px.z >> 6) & 63u, (px.z >> 12) & 63u);
			c = ((c * cover + bc * (31u - cover)) * 2115u) >> 16;
			a = ((a * cover + ba * (31u - cover)) * 2115u) >> 16;
		}
	}
	o = uvec4(c.r | c.g << 6 | c.b << 12 | a << 24, 0u, 0u, 0u);
}
