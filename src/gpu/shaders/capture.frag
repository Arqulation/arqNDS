#version 450
#extension GL_GOOGLE_include_directive : require
// A display capture made again at the render's resolution, into the renderer's copy of the bank it
// writes: a quarter of the captures texture a bank, each texel scale by scale pixels, 256 texels to a
// row. As video2d.c's capture: source A, engine A's graphics with its 3D at the render's resolution (or
// the 3D alone), source B, the VRAM (the renderer's copy where a capture wrote it), or the two blended
// by EVA and EVB, at 5 bits a channel with the alpha bit.

// The capture's video2dKeep3dInfo words (video.h's Video2dCapture), with each line's word in row 192
layout(set = 0, binding = 0) uniform usampler2D info;
// Engine A's graphics before master brightness (RGB666), each captured line
layout(set = 0, binding = 1) uniform usampler2D graphics;
layout(set = 0, binding = 2) uniform usampler2D frame0;
layout(set = 0, binding = 3) uniform usampler2D frame1;
// Source B: the VRAM halfword, with bit 16 set where the copy has it
layout(set = 0, binding = 4) uniform usampler2D sourceB;
// The read bank's quarter of the captures texture as it was before
layout(set = 0, binding = 5) uniform usampler2D before;
layout(push_constant) uniform Constants {
	uint dispcapcnt;
	int scale;
	// The bank written, and how many lines were captured
	int bank;
	int lines;
	// Source B's first texel in the read bank
	uint readTexel;
} k;

layout(location = 0) out uvec4 o;

#include "engine.glsl"

void main() {
	ivec2 q = ivec2(gl_FragCoord.xy) - ivec2(k.bank & 1, k.bank >> 1) * 256 * k.scale;
	ivec2 t = q / k.scale, sub = q - t * k.scale;
	uint c = k.dispcapcnt;
	uint size = (c >> 20) & 3u;
	int width = size == 0u ? 128 : 256;
	int height = size == 1u ? 64 : size == 3u ? 192 : 128;
	// The texel's place in the capture.
	uint j = (uint(t.x + t.y * 256) - ((c >> 18) & 3u) * 0x4000u) & 0xFFFFu;
	int line = int(j) / width, x = int(j) % width;
	if (line >= min(height, k.lines)) {
		discard;
	}
	ivec2 at = ivec2(x, line);
	ivec2 h = at * k.scale + sub;
	// Source A, at 5 bits a channel.
	uvec3 ca;
	bool alphaA = true;
	if ((c & (1u << 24)) != 0u) {
		uint line3d = texelFetch(info, ivec2(line, 192), 0).r;
		uint px = (line3d & 0x200000u) != 0u ? texelFetch(frame1, h, 0).r : texelFetch(frame0, h, 0).r;
		ca = rgb(px) >> 1;
		alphaA = ((px >> 24) & 31u) != 0u;
	} else {
		uint word = texelFetch(info, at, 0).r;
		ca = (((word >> 18) & 7u) != 0u ? over3d(word, texelFetch(info, ivec2(line, 192), 0).r, h, k.scale) : rgb(texelFetch(graphics, at, 0).r)) >> 1;
	}
	uint fromA = ca.r | ca.g << 5 | ca.b << 10 | (alphaA ? 0x8000u : 0u);
	// Source B.
	uint b = texelFetch(sourceB, at, 0).r;
	uint vb = b & 0xFFFFu;
	if ((b & 0x10000u) != 0u) {
		uint texel = (k.readTexel + uint(line * 256 + x)) & 0xFFFFu;
		vb = texelFetch(before, ivec2(int(texel & 255u), int(texel >> 8)) * k.scale + sub, 0).r & 0xFFFFu;
	}
	uint source = (c >> 29) & 3u;
	uint result;
	if (source == 0u) {
		result = fromA;
	} else if (source == 1u) {
		result = vb;
	} else {
		uint eva = min(c & 31u, 16u), evb = min((c >> 8) & 31u, 16u);
		bool alphaB = (vb & 0x8000u) != 0u;
		uint fa = alphaA ? eva : 0u, fb = alphaB ? evb : 0u;
		result = 0u;
		for (int s = 0; s < 15; s += 5) {
			uint v = (((fromA >> s) & 31u) * fa + ((vb >> s) & 31u) * fb) / 16u;
			result |= min(v, 31u) << s;
		}
		result |= (alphaA && eva > 0u) || (alphaB && evb > 0u) ? 0x8000u : 0u;
	}
	o = uvec4(result, 0u, 0u, 0u);
}
