#version 450
#extension GL_GOOGLE_include_directive : require
// The frontend's picture at the render's resolution: the screens as the core laid them out at the
// console's (the 2D engines' pixels, the cursor and the gap), with the 3D drawn at the render's
// resolution wherever engine A showed it. video.h's video2dKeep3dInfo says where and how: the 3D pixel
// as it is, blended by its alpha over the layer below it, or brightened or darkened by BLDY, then the
// master brightness, as video2d.c's compose and masterBright work them. Where the 3D at the render's
// resolution has no pixel, the layer below shows. Where a screen shows a texel a display capture wrote
// (video2dSourceInfo), the renderer's copy of it at the render's resolution (gpuCapture) shows instead,
// blended and brightened the same way. Background and overlay images (gpuSetImage) go behind the
// screens, in the space around them, and over everything, at their own resolution.

layout(set = 0, binding = 0) uniform sampler2D layout2d;
// video2dKeep3dInfo's words: for each engine (A from row 0, B from row 193), rows of a word per pixel,
// then a row of a word per line
layout(set = 0, binding = 1) uniform usampler2D info;
// The two 3D frames (gpu3d.c's buffers) at the render's resolution, RGB666 with alpha in bits 24-28
layout(set = 0, binding = 2) uniform usampler2D frame0;
layout(set = 0, binding = 3) uniform usampler2D frame1;
// The background and overlay images, 0xAARRGGBB, stretched over the picture as shown
layout(set = 0, binding = 4) uniform sampler2D background;
layout(set = 0, binding = 5) uniform sampler2D overlay;
// video2dSourceInfo's words (engine A's rows 0-191, B's from 192), and the captured banks at the
// render's resolution (gpuCapture's: a quarter a bank, a texel scale by scale pixels, 256 to a row)
layout(set = 0, binding = 6) uniform usampler2D sources;
layout(set = 0, binding = 7) uniform usampler2D captures;
layout(push_constant) uniform Constants {
	// The layout's size at the console's resolution
	ivec2 size;
	// Where the top and bottom screens are in it (x below 0 for a screen not shown), and how many of its
	// pixels a console pixel is on each (where they overlap, the one with fewer is on top)
	ivec2 top;
	ivec2 bottom;
	int scale;
	int topZoom, bottomZoom;
	// A second showing of one screen at the console's size (x below 0 for none): the top one, or the
	// bottom one with copyIsTop 0
	ivec2 copy;
	int copyIsTop;
	// Quarter turns clockwise of the picture as shown
	int turns;
	// 1 with a background image, 2 with an overlay image, 4 with captures
	int images;
} k;

layout(location = 0) in vec2 at;
layout(location = 0) out vec4 o;

#include "engine.glsl"

// A captured texel at the render's resolution (sub, the pixel's place in it), as the word's op has it:
// as it is, brightened or darkened by BLDY, or blended by EVA and EVB over the layer below.
uvec3 captured(uint source, uint word, uint line, ivec2 sub) {
	uint bank = (source >> 16) & 3u, texel = source & 0xFFFFu, op = (word >> 18) & 7u;
	ivec2 q = (ivec2(int(bank & 1u), int(bank >> 1)) * 256 + ivec2(int(texel & 255u), int(texel >> 8))) * k.scale + clamp(sub, ivec2(0), ivec2(k.scale - 1));
	uint w = texelFetch(captures, q, 0).r;
	uvec3 c = uvec3(w & 31u, (w >> 5) & 31u, (w >> 10) & 31u) << 1;
	if (op == 5u) {
		return min((c * ((source >> 19) & 31u) + rgb(word) * ((source >> 24) & 31u)) >> 4, uvec3(63u));
	}
	if (op == 3u || op == 4u) {
		return brighten(c, line & 31u, op == 3u);
	}
	return c;
}

vec4 screens() {
	// Where on the layout, before it turns, this pixel of the shown picture is.
	vec2 a = k.turns == 1 ? vec2(at.y, 1.0 - at.x) : k.turns == 2 ? 1.0 - at : k.turns == 3 ? vec2(1.0 - at.y, at.x) : at;
	ivec2 p = clamp(ivec2(a * vec2(k.size * k.scale)), ivec2(0), k.size * k.scale - 1);
	ivec2 l = p / k.scale;
	vec4 o = vec4(texelFetch(layout2d, l, 0).rgb, 1.0);
	bool inTop = k.top.x >= 0 && all(greaterThanEqual(l, k.top)) && all(lessThan(l, k.top + ivec2(256, 192) * k.topZoom));
	bool inBottom = k.bottom.x >= 0 && all(greaterThanEqual(l, k.bottom)) && all(lessThan(l, k.bottom + ivec2(256, 192) * k.bottomZoom));
	bool onTop = inTop && (!inBottom || k.topZoom <= k.bottomZoom);
	ivec2 origin = onTop ? k.top : k.bottom;
	int zoom = onTop ? k.topZoom : k.bottomZoom;
	if (!onTop && !inBottom) {
		if (k.copy.x < 0 || any(lessThan(l, k.copy)) || any(greaterThanEqual(l, k.copy + ivec2(256, 192)))) {
			// The space around the screens.
			return (k.images & 1) != 0 ? vec4(texture(background, at).rgb, 1.0) : o;
		}
		onTop = k.copyIsTop != 0;
		origin = k.copy;
		zoom = 1;
	}
	ivec2 s = (l - origin) / zoom;
	// The pixel's place on the screen at the render's resolution.
	ivec2 h = (p - origin * k.scale) / zoom;
	// The engine on this screen.
	uint lineA = texelFetch(info, ivec2(s.y, 192), 0).r;
	int engine = ((lineA & 0x400000u) != 0u) == onTop ? 0 : 1;
	uint line = engine == 0 ? lineA : texelFetch(info, ivec2(s.y, 385), 0).r;
	uint word = texelFetch(info, s + ivec2(0, 193 * engine), 0).r;
	if (((word >> 18) & 7u) == 0u) {
		return o;
	}
	uint source = (k.images & 4) != 0 ? texelFetch(sources, s + ivec2(0, 192 * engine), 0).r : 0u;
	uvec3 c;
	if ((source & (1u << 18)) != 0u) {
		c = captured(source, word, line, h - s * k.scale);
	} else if (engine == 0 && (line & 0x800000u) != 0u) {
		// Engine A's graphics, with its 3D
		c = over3d(word, line, h, k.scale);
	} else {
		return o;
	}
	uint mode = (line >> 10) & 3u, factor = (line >> 5) & 31u;
	if ((mode == 1u || mode == 2u) && factor != 0u) {
		c = brighten(c, factor, mode == 1u);
	}
	return vec4(vec3(c << 2 | c >> 4) / 255.0, 1.0);
}

void main() {
	o = screens();
	if ((k.images & 2) != 0) {
		vec4 v = texture(overlay, at);
		o = vec4(mix(o.rgb, v.rgb, v.a), 1.0);
	}
}
