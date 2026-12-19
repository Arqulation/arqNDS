#version 450
#extension GL_GOOGLE_include_directive : require
// A pixel of one of fast.vert's triangles: the polygon's color and texel by its mode (modulation, decal,
// toon or highlight) and the alpha test, as polygon.glsl has them, into a plain color target that the
// GPU's depth test and blending look after. No edges, fog, anti-aliasing, shadow polygons or ID rules.

#include "ds.glsl"

layout(set = 0, binding = 1) uniform sampler2D atlas;
layout(push_constant) uniform Constants {
	uvec4 toon[4];
	uint disp3dcnt;
	uint alphaRef;
	int scale;
	uint lines;
	int texScale;
} k;

layout(location = 0) noperspective in vec4 vColor;
layout(location = 1) noperspective in vec2 vTex;
layout(location = 2) flat in uvec4 vShape;
layout(location = 0) out vec4 o;

int truncated(float v) {
	return int(v + (v < 0.0 ? -1.0 / 512.0 : 1.0 / 512.0));
}

void main() {
	uint attr = vShape.x, param = vShape.y;
	int mode = int((attr >> 4) & 3u);
	int va = int((attr >> 16) & 31u);
	float iw = vColor.x == 0.0 ? 1e-9 : vColor.x;
	ivec3 vc = clamp(ivec3(truncated(vColor.y / iw), truncated(vColor.z / iw), truncated(vColor.w / iw)), ivec3(0), ivec3(63));
	bool textured = (k.disp3dcnt & 1u) != 0u && ((param >> 26) & 7u) != 0u;
	ivec4 t = ivec4(63, 63, 63, 31);
	if (textured) {
		int width = (8 << int((param >> 20) & 7u)) * k.texScale, height = (8 << int((param >> 23) & 7u)) * k.texScale;
		int ts = (truncated(vTex.x / iw) * k.texScale) >> 4;
		int tt = (truncated(vTex.y / iw) * k.texScale) >> 4;
		int s = 0, u = 0;
		if ((param & (1u << 16)) != 0u) {
			s = ts & (width - 1);
			s = (param & (1u << 18)) != 0u && (ts & width) != 0 ? s ^ (width - 1) : s;
		} else {
			s = clamp(ts, 0, width - 1);
		}
		if ((param & (1u << 17)) != 0u) {
			u = tt & (height - 1);
			u = (param & (1u << 19)) != 0u && (tt & height) != 0 ? u ^ (height - 1) : u;
		} else {
			u = clamp(tt, 0, height - 1);
		}
		ivec2 origin = ivec2(int(vShape.z & 0xFFFFu), int(vShape.z >> 16));
		t = ivec4(round(texelFetch(atlas, origin + ivec2(s, u), 0) * 255.0));
	}
	ivec3 c = vc;
	int alpha = va;
	if (mode == 1) {
		if (textured) {
			c = t.a == 0 ? vc : t.a == 31 ? t.rgb : (t.rgb * t.a + vc * (63 - t.a)) >> 6;
		}
	} else if (mode == 2) {
		ivec3 sc = ivec3(expandColor(half16(k.toon, uint(vc.r >> 1) & 31u)));
		c = ((t.rgb + 1) * (sc + 1) - 1) >> 6;
		if ((k.disp3dcnt & 2u) != 0u) {
			c = min(c + sc, ivec3(63));
		}
		alpha = ((t.a + 1) * (va + 1) - 1) >> 5;
	} else if (textured) {
		c = ((t.rgb + 1) * (vc + 1) - 1) >> 6;
		alpha = ((t.a + 1) * (va + 1) - 1) >> 5;
	}
	if (alpha == 0 || ((k.disp3dcnt & 4u) != 0u && uint(alpha) <= k.alphaRef)) {
		discard;
	}
	o = vec4(vec3(c) / 63.0, float(alpha) / 31.0);
}
