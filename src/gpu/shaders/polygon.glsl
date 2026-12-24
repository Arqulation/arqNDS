// A pixel of one line of one of gpu.c's polygons, which scene.vert found the polygon covers: its color,
// texture coordinates and depth across the span from the left edge to the right, the first two by 1/W.
// Then the depth test (less, or equal within 200h), shadow polygons' mask, the texel (repeated, flipped
// or clamped), the polygon's mode (modulation, decal, toon or highlight, shadow), the alpha test, and
// for a translucent pixel the ID test and alpha blending. The pixel under it comes from the target as
// the polygons before left it (ds.glsl's words), and the new one goes back, or nothing where the rules
// leave the pixel as it was. Its depth goes into the depth target too, for opaque runs after it.
//
// With OPAQUE (opaque.frag), for the opaque polygons gpu.c draws without reading the target: their
// pixels are all opaque or not drawn, and the depth target does the depth test (less).

#include "ds.glsl"

// With PLAIN, for the polygons most games draw most: modulated or untextured, and not wire-frame. The
// rest of the modes left out leaves the shader fewer registers.

#ifndef OPAQUE
layout(input_attachment_index = 0, set = 0, binding = 0) uniform usubpassInput target;
#endif
// The textures as gpu3d.c's texel() gives them: red, green and blue 0 to 63, alpha 0 to 31, as bytes.
layout(set = 0, binding = 1) uniform sampler2D atlas;
// The toon table (two 15-bit colors a word), DISP3DCNT, the alpha test's reference, the scale and
// where lines.frag's lines start.
layout(push_constant) uniform Constants {
	uvec4 toon[4];
	uint disp3dcnt;
	uint alphaRef;
	int scale;
	uint lines;
	int texScale;
} k;

// scene.vert's: few inputs, as each takes a register for the whole of the shader, and some GPUs run fewer
// pixels at once the more registers it has. The polygon in bits (P_*), its texture's place in the atlas,
// the left and right edges' x (16 bits each) and its least depth.
layout(location = 0) flat in uvec4 vPoly;
// Depth, 1/W, red and green on the left edge, then blue and the texture coordinates; and the same on the
// right. The difference is taken here, as some compilers make one instruction of a value between the two.
layout(location = 1) flat in vec4 vLeftA;
layout(location = 2) flat in vec3 vLeftB;
layout(location = 3) flat in vec4 vRightA;
layout(location = 4) flat in vec3 vRightB;
// For anti-aliasing, the left edge's and the right's: the first and last pixel it passes on the line
// (16 bits each) where it's x-major (P_LEFT_RUN, P_RIGHT_RUN), or where it crosses the line exactly.
layout(location = 5) flat in uvec2 vEdges;
layout(location = 0) out uvec4 o;

// A value truncated as gpu3d.c converts it, nudged away from 0 first: a whole number that 32-bit
// floats leave just short of itself is that number.
int truncated(float v) {
	return int(v + (v < 0.0 ? -1.0 / 512.0 : 1.0 / 512.0));
}

// The new pixel, with its depth in the depth target.
void put(uvec4 pixel) {
	o = pixel;
	gl_FragDepth = depthOf(pixel.y);
}

void main() {
	uint poly = vPoly.x;
	bool textured = (poly & P_TEXTURED) != 0u;
	int N = k.scale;
	int x = int(gl_FragCoord.x);
	int leftX = low16(vPoly.z), rightX = high16(vPoly.z);
	int polyAlpha = int((poly >> 4) & 31u);
	uint id = (poly >> 10) & 63u;
#ifdef PLAIN
	const int mode = 0;
	const bool wire = false;
#else
	int mode = int(poly & 3u);
	bool wire = polyAlpha == 0;
#endif
	bool edge = x < leftX + N || x >= rightX || (poly & P_ENDS) != 0u;
	// Anti-aliasing, for opaque polygons (bit 3: translucent by its alpha or its texture's format)
	bool aa = (k.disp3dcnt & 0x10u) != 0u && (poly & P_TRANSLUCENT) == 0u && !wire && mode != 3;
	bool toBelow = false;
	if (wire && !edge) {
		discard;
	}
	float width = float(rightX - leftX);
	float f = width > 0.0 ? clamp(float(x - leftX) / width, 0.0, 1.0) : 0.0;
	uint depth = vPoly.w + uint(max(truncated(vLeftA.x + (vRightA.x - vLeftA.x) * f), 0));
	if ((poly & P_WBUFFER) != 0u) {
		// W-buffered: W itself, from the interpolated 1/W (gpu3d.c's wDepth), as W isn't linear across
		// the span.
		float iw = vLeftA.y + (vRightA.y - vLeftA.y) * f;
		float w = iw > 0.0 ? 1.0 / iw : 16777215.0;
		depth = uint(min(w, 16777215.0));
	}
#ifdef OPAQUE
	uvec4 before = uvec4(0u);
	uvec2 under = uvec2(0u);
	bool pass = true;
#else
	uvec4 before = subpassLoad(target);
	uvec2 under = before.xy;
	uint old = under.y & 0xFFFFFFu;
	bool pass = (poly & P_EQUAL) != 0u ? depth + 0x200u >= old && depth <= old + 0x200u : depth < old;
#endif
	if (mode == 3) {
		// Shadow polygons: ID 0 marks the mask where it passes the depth test; the others draw where it
		// isn't marked, over pixels of another ID, clearing it as they go.
		if (id == 0u) {
			if (!pass) {
				discard;
			}
			put(uvec4(under.x, under.y | F_SHADOW, before.zw));
			return;
		}
		if ((under.y & F_SHADOW) != 0u) {
			put(uvec4(under.x, under.y & ~F_SHADOW, before.zw));
			return;
		}
		if (!pass || ((under.y >> 24) & 63u) == id) {
			discard;
		}
	} else if (!pass) {
		// With anti-aliasing, an opaque polygon's pixel behind an edge pixel but in front of the layer
		// under it goes into that layer instead, so a mesh's edges blend with their neighbors rather than
		// with what is behind the mesh.
		if (!aa || ((before.z >> 24) & 31u) >= 31u || depth >= (before.w & 0xFFFFFFu)) {
			discard;
		}
		toBelow = true;
	}
	float iw = vLeftA.y + (vRightA.y - vLeftA.y) * f;
	iw = iw == 0.0 ? 1e-9 : iw;
	ivec3 vc = ivec3(truncated((vLeftA.z + (vRightA.z - vLeftA.z) * f) / iw), truncated((vLeftA.w + (vRightA.w - vLeftA.w) * f) / iw),
	                 truncated((vLeftB.x + (vRightB.x - vLeftB.x) * f) / iw));
	ivec4 t = ivec4(63, 63, 63, 31);
	if (textured) {
		// With texture upscaling the atlas holds texScale texels for each of the console's, which the
		// coordinates' fraction picks among.
		int width = (8 << int((poly >> 20) & 7u)) * k.texScale, height = (8 << int((poly >> 23) & 7u)) * k.texScale;
		int ts = (truncated((vLeftB.y + (vRightB.y - vLeftB.y) * f) / iw) * k.texScale) >> 4;
		int tt = (truncated((vLeftB.z + (vRightB.z - vLeftB.z) * f) / iw) * k.texScale) >> 4;
		int s = 0, u = 0;
		if ((poly & (1u << 16)) != 0u) {
			s = ts & (width - 1);
			s = (poly & (1u << 18)) != 0u && (ts & width) != 0 ? s ^ (width - 1) : s;
		} else {
			s = clamp(ts, 0, width - 1);
		}
		if ((poly & (1u << 17)) != 0u) {
			u = tt & (height - 1);
			u = (poly & (1u << 19)) != 0u && (tt & height) != 0 ? u ^ (height - 1) : u;
		} else {
			u = clamp(tt, 0, height - 1);
		}
		ivec2 origin = ivec2(int(vPoly.y & 0xFFFFu), int(vPoly.y >> 16));
		t = ivec4(round(texelFetch(atlas, origin + ivec2(s, u), 0) * 255.0));
	}
	int va = wire ? 31 : polyAlpha;
	ivec3 c = vc;
	int alpha = va;
	uint d3 = k.disp3dcnt;
	if (mode == 1) {
		// Decal
		if (textured) {
			c = t.a == 0 ? vc : t.a == 31 ? t.rgb : (t.rgb * t.a + vc * (63 - t.a)) >> 6;
		}
	} else if (mode == 2) {
		// Toon, or highlight with DISP3DCNT bit 1: the table's color for the red's level
		ivec3 sc = ivec3(expandColor(half16(k.toon, uint(vc.r >> 1) & 31u)));
		c = ((t.rgb + 1) * (sc + 1) - 1) >> 6;
		if ((d3 & 2u) != 0u) {
			c = min(c + sc, ivec3(63));
		}
		alpha = ((t.a + 1) * (va + 1) - 1) >> 5;
	} else if (textured) {
		// Modulation, and shadow polygons
		c = ((t.rgb + 1) * (vc + 1) - 1) >> 6;
		alpha = ((t.a + 1) * (va + 1) - 1) >> 5;
	}
	if (alpha == 0 || ((d3 & 4u) != 0u && uint(alpha) <= k.alphaRef)) {
		discard;
	}
	bool fog = (poly & P_FOG) != 0u;
	if (toBelow) {
		if (alpha < 31) {
			discard;
		}
		put(uvec4(under.x, under.y, packColor(uvec3(c), 31u) | (before.z & (31u << 24)), depth));
		return;
	}
#ifndef OPAQUE
	if (alpha < 31) {
		if ((under.x & F_TRANS) != 0u && (under.x >> 26) == id) {
			discard;
		}
		int oa = int((under.x >> 18) & 31u);
		if ((d3 & 8u) != 0u && oa != 0) {
			ivec3 oc = ivec3(under.x & 63u, (under.x >> 6) & 63u, (under.x >> 12) & 63u);
			c = (c * (alpha + 1) + oc * (31 - alpha)) >> 5;
			alpha = max(alpha, oa);
		}
		uint flags = (under.x & (F_EDGE | (fog ? F_FOG : 0u))) | F_TRANS | id << 26;
		uint depthWord = (poly & P_DEPTH) != 0u ? (under.y & ~0xFFFFFFu) | depth : under.y;
		put(uvec4(packColor(uvec3(c), uint(alpha)) | flags, depthWord, COVERED, before.w));
		return;
	}
#endif
	uint flags = (fog ? F_FOG : 0u) | (edge ? F_EDGE : 0u);
	uvec2 below = uvec2(COVERED, 0u);
	if (aa) {
		// How much of the pixel the polygon covers, in 32nds: beside an edge that moves a pixel or less
		// a line, the share on the polygon's side of where it crosses the line; along an x-major edge's
		// pixels on the line, rising from the outside in. What the pixel showed before goes below it.
		float cover = 1.0;
		if ((poly & P_LEFT_RUN) != 0u) {
			int first = low16(vEdges.x), last = high16(vEdges.x);
			if (x >= first && x <= last) {
				cover = float(x - first + 1) / float(last - first + 2);
			}
		} else {
			cover = min(cover, float(x) + 1.0 - uintBitsToFloat(vEdges.x));
		}
		if ((poly & P_RIGHT_RUN) != 0u) {
			int first = low16(vEdges.y), last = high16(vEdges.y);
			if (x >= first && x <= last) {
				cover = min(cover, float(last - x + 1) / float(last - first + 2));
			}
		} else {
			cover = min(cover, uintBitsToFloat(vEdges.y) - float(x));
		}
		uint c32 = uint(clamp(int(cover * 31.0 + 0.5), 1, 31));
		below = uvec2((under.x & 0x7FFFFFu) | c32 << 24, under.y & 0xFFFFFFu);
	}
	put(uvec4(packColor(uvec3(c), 31u) | flags, depth | id << 24 | (under.y & F_SHADOW), below));
}
