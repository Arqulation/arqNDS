#version 450
// The frontend's picture at the render's resolution: the screens as the core laid them out at the
// console's (the 2D engines' pixels, the cursor and the gap), with the 3D drawn at the render's
// resolution wherever engine A showed it. video.h's video2dKeep3dInfo says where and how: the 3D pixel
// as it is, blended by its alpha over the layer below it, or brightened or darkened by BLDY, then the
// master brightness, as video2d.c's compose and masterBright work them. Where the 3D at the render's
// resolution has no pixel, the layer below shows. Background and overlay images (gpuSetImage) go behind
// the screens, in the space around them, and over everything, at their own resolution.

layout(set = 0, binding = 0) uniform sampler2D layout2d;
// video2dKeep3dInfo's words: rows 0-191 a word per pixel, row 192 a word per line
layout(set = 0, binding = 1) uniform usampler2D info;
// The two 3D frames (gpu3d.c's buffers) at the render's resolution, RGB666 with alpha in bits 24-28
layout(set = 0, binding = 2) uniform usampler2D frame0;
layout(set = 0, binding = 3) uniform usampler2D frame1;
// The background and overlay images, 0xAARRGGBB, stretched over the picture as shown
layout(set = 0, binding = 4) uniform sampler2D background;
layout(set = 0, binding = 5) uniform sampler2D overlay;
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
	// 1 with a background image, 2 with an overlay image
	int images;
} k;

layout(location = 0) in vec2 at;
layout(location = 0) out vec4 o;

uvec3 rgb(uint c) {
	return uvec3(c & 63u, (c >> 6) & 63u, (c >> 12) & 63u);
}

// video2d.c's brighten4: up towards white, or down towards black, by y sixteenths.
uvec3 brighten(uvec3 c, uint y, bool up) {
	return up ? c + (((uvec3(63u) - c) * y) >> 4) : c - ((c * y) >> 4);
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
	uint line = texelFetch(info, ivec2(s.y, 192), 0).r;
	// Engine A's graphics on this screen, on this line
	if ((line & 0x800000u) == 0u || ((line & 0x400000u) != 0u) != onTop) {
		return o;
	}
	uint word = texelFetch(info, s, 0).r;
	uint op = (word >> 18) & 7u;
	if (op == 0u) {
		return o;
	}
	// The pixel's place on the 3D frame, at the render's resolution.
	ivec2 h = (p - origin * k.scale) / zoom;
	int x = (h.x + int((line >> 12) & 511u) * k.scale) % (512 * k.scale);
	uvec3 c = rgb(word);
	if (x < 256 * k.scale) {
		ivec2 q = ivec2(x, h.y);
		uint px = (line & 0x200000u) != 0u ? texelFetch(frame1, q, 0).r : texelFetch(frame0, q, 0).r;
		uint a = (px >> 24) & 31u;
		if (a != 0u) {
			uvec3 c3 = rgb(px);
			uint y = line & 31u;
			if (op == 2u) {
				uint fa = a >> 1;
				c = min((c3 * fa + c * (16u - fa)) >> 4, uvec3(63u));
			} else if (op == 3u) {
				c = brighten(c3, y, true);
			} else if (op == 4u) {
				c = brighten(c3, y, false);
			} else {
				c = c3;
			}
		}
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
