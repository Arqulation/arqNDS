// The frontend's picture at the render's resolution: the screens as the core laid them out at the
// console's (the 2D engines' pixels, the cursor and the gap), with the 3D drawn at the render's
// resolution wherever engine A showed it. video.h's video2dKeep3dInfo says where and how: the 3D pixel
// as it is, blended by its alpha over the layer below it, or brightened or darkened by BLDY, then the
// master brightness, as video2d.c's compose and masterBright work them. Where the 3D at the render's
// resolution has no pixel, the layer below shows. Where a screen shows a texel a display capture wrote
// (video2dSourceInfo), the renderer's copy of it at the render's resolution (gpuCapture) shows instead,
// blended and brightened the same way. Background and overlay images (gpuSetImage) go behind the
// screens, in the space around them, and over everything, at their own resolution.
//
// With PLAIN (plainpicture.frag), all of it but captures and the layers sampled again, which take a shader
// many registers, and so make some GPUs run fewer pixels at once: gpu.c draws the picture with that, then
// just the parts that have them with all of this (picture.vert's rectangles).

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
// video2dAffine's memory (256 words a row) and lines (a row a line, engine A's then B's)
layout(set = 0, binding = 8) uniform usampler2D affineMemory;
layout(set = 0, binding = 9) uniform usampler2D affineRows;
// The large screen's layout pixels under the inset screen, a row its width, for a see-through inset
layout(set = 0, binding = 10) uniform sampler2D under;
layout(push_constant) uniform Constants {
	// The layout's size at the console's resolution
	ivec2 size;
	// Where the top and bottom screens are in it (x below 0 for a screen not shown), and how many of its
	// pixels a console pixel is on each (where they overlap, the one with fewer is on top)
	ivec2 top;
	ivec2 bottom;
	int scale;
	int topZoom, bottomZoom;
	// How many of the shown picture's pixels one of the layout's is: scale, or less
	int outScale;
	// A second showing of one screen, copyZoom of the layout's pixels a console pixel (x below 0 for none): the top one, or the
	// bottom one with copyIsTop 0
	ivec2 copy;
	int copyIsTop;
	// Quarter turns clockwise of the picture as shown
	int turns;
	// 1 with a background image, 2 with an overlay image, 4 with captures; 8 and 16 with engine A's and
	// engine B's rotated and scaled BGs to sample again, 64 and 128 with their OBJs, 32 with sources
	int images;
	// How much of the inset screen shows over the large one, in 256ths (256 for all of it)
	int insetAlpha;
	int copyZoom;
} k;

layout(location = 0) in vec2 at;
layout(location = 0) out vec4 o;

#include "engine.glsl"

#ifndef PLAIN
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

uint memory8(uint at) {
	uint w = texelFetch(affineMemory, ivec2(int((at >> 2) & 255u), int(at >> 10)), 0).r;
	return (w >> ((at & 3u) * 8u)) & 255u;
}

uint memory16(uint at) {
	uint w = texelFetch(affineMemory, ivec2(int((at >> 2) & 255u), int(at >> 10)), 0).r;
	return (w >> ((at & 2u) * 8u)) & 0xFFFFu;
}

// An engine's BG VRAM offset in video2dAffine's memory.
uint bgVram(int engine, uint offset) {
	return engine == 0 ? offset & 0x7FFFFu : 0x80000u + (offset & 0x1FFFFu);
}

int floorDiv(int a, int b) {
	return a >= 0 ? a / b : -((-a + b - 1) / b);
}

// A rotated or scaled BG (bg 0 for BG2, 1 for BG3) at the render's resolution, as video2d.c's
// affineDraw samples it: sub is the place in the console's pixel s. Bit 15 is set where it shows.
uint affineColor(int engine, int bg, ivec2 s, ivec2 sub) {
	int row = engine * 192 + s.y, at = 256 + bg * 16;
	uint control = texelFetch(affineRows, ivec2(at + 6, row), 0).r;
	int x0 = int(texelFetch(affineRows, ivec2(at, row), 0).r), y0 = int(texelFetch(affineRows, ivec2(at + 1, row), 0).r);
	int pa = int(texelFetch(affineRows, ivec2(at + 2, row), 0).r), pb = int(texelFetch(affineRows, ivec2(at + 3, row), 0).r);
	int pc = int(texelFetch(affineRows, ivec2(at + 4, row), 0).r), pd = int(texelFetch(affineRows, ivec2(at + 5, row), 0).r);
	int n = k.scale, sx = s.x * n + sub.x;
	int ix = (x0 + floorDiv(pa * sx + pb * sub.y, n)) >> 8, iy = (y0 + floorDiv(pc * sx + pd * sub.y, n)) >> 8;
	uint kind = (control >> 16) & 7u, size = (control >> 14) & 3u;
	int width, height;
	if (kind <= 1u) {
		width = height = 128 << size;
	} else if (kind == 4u) {
		width = size != 0u ? 1024 : 512;
		height = size != 0u ? 512 : 1024;
	} else {
		width = size == 0u ? 128 : size == 1u ? 256 : 512;
		height = size == 0u ? 128 : size == 1u ? 256 : size == 2u ? 256 : 512;
	}
	if ((control & 0x2000u) != 0u) {
		ix &= width - 1;
		iy &= height - 1;
	} else if (ix < 0 || iy < 0 || ix >= width || iy >= height) {
		return 0u;
	}
	uint ux = uint(ix), uy = uint(iy);
	uint charBase = texelFetch(affineRows, ivec2(at + 7, row), 0).r;
	uint screenBase = texelFetch(affineRows, ivec2(at + 8, row), 0).r;
	uint bitmapBase = texelFetch(affineRows, ivec2(at + 9, row), 0).r;
	uint index;
	if (kind == 3u) {
		uint c = memory16(bgVram(engine, bitmapBase + (uy * uint(width) + ux) * 2u));
		return c;
	}
	if (kind == 0u) {
		uint tile = memory8(bgVram(engine, screenBase + (uy >> 3) * uint(width >> 3) + (ux >> 3)));
		index = memory8(bgVram(engine, charBase + tile * 64u + (uy & 7u) * 8u + (ux & 7u)));
	} else if (kind == 1u) {
		uint entry = memory16(bgVram(engine, screenBase + ((uy >> 3) * uint(width >> 3) + (ux >> 3)) * 2u));
		uint tx = (ux & 7u) ^ ((entry & 0x400u) != 0u ? 7u : 0u), ty = (uy & 7u) ^ ((entry & 0x800u) != 0u ? 7u : 0u);
		index = memory8(bgVram(engine, charBase + (entry & 0x3FFu) * 64u + ty * 8u + tx));
		if (index != 0u && (control & 0x100000u) != 0u) {
			uint slot = 0xA0000u + uint(engine * 2 + bg) * 0x2000u;
			return memory16(slot + ((entry >> 12) * 256u + index) * 2u) | 0x8000u;
		}
	} else {
		index = memory8(bgVram(engine, (kind == 4u ? 0u : bitmapBase) + uy * uint(width) + ux));
	}
	return index == 0u ? 0u : (texelFetch(affineRows, ivec2(int(index), row), 0).r & 0x7FFFu) | 0x8000u;
}

const int objWidths[16] = int[16](8, 16, 32, 64, 16, 32, 32, 64, 8, 8, 16, 32, 8, 8, 8, 8);
const int objHeights[16] = int[16](8, 16, 32, 64, 8, 8, 16, 32, 16, 32, 32, 64, 8, 8, 8, 8);

uint row(int engine, int y, int word) {
	return texelFetch(affineRows, ivec2(word, engine * 192 + y), 0).r;
}

// An OAM halfword of the line's copy.
uint oam16(int engine, int y, int at) {
	return (row(engine, y, 288 + (at >> 2)) >> ((at & 2) * 8)) & 0xFFFFu;
}

// A turned or scaled OBJ (number n) at the render's resolution, as video2d.c's objects samples it: sub is
// the place in the console's pixel s. Bit 15 is set where it shows.
uint objColor(int engine, int n, ivec2 s, ivec2 sub) {
	uint a0 = oam16(engine, s.y, n * 8), a1 = oam16(engine, s.y, n * 8 + 2), a2 = oam16(engine, s.y, n * 8 + 4);
	uint dispcnt = row(engine, s.y, 800);
	int shape = int((a0 >> 14) & 3u), size = int((a1 >> 14) & 3u);
	int w = objWidths[shape * 4 + size], h = objHeights[shape * 4 + size];
	int bw = w, bh = h;
	if ((a0 & 0x200u) != 0u) {
		bw *= 2;
		bh *= 2;
	}
	int dy = (s.y - int(a0 & 255u)) & 255;
	int x = int(a1 & 0x1FFu);
	x -= (x & 0x100) != 0 ? 512 : 0;
	int param = int((a1 >> 9) & 31u);
	int pa = int(oam16(engine, s.y, param * 32 + 6) << 16) >> 16, pb = int(oam16(engine, s.y, param * 32 + 14) << 16) >> 16;
	int pc = int(oam16(engine, s.y, param * 32 + 22) << 16) >> 16, pd = int(oam16(engine, s.y, param * 32 + 30) << 16) >> 16;
	int n0 = k.scale;
	int cx = (s.x - x - bw / 2) * n0 + sub.x, cy = (dy - bh / 2) * n0 + sub.y;
	int tx = floorDiv(pa * cx + pb * cy, 256 * n0) + w / 2, ty = floorDiv(pc * cx + pd * cy, 256 * n0) + h / 2;
	if (tx < 0 || ty < 0 || tx >= w || ty >= h) {
		return 0u;
	}
	uint base = engine == 0 ? 0xA8000u : 0xE8000u, mask = engine == 0 ? 0x3FFFFu : 0x1FFFFu;
	uint tile = a2 & 0x3FFu;
	if (((a0 >> 10) & 3u) == 3u) {
		uint at;
		if ((dispcnt & 0x40u) != 0u) {
			at = tile * ((dispcnt & (1u << 22)) != 0u ? 256u : 128u) + uint(ty * w + tx) * 2u;
		} else {
			uint maskX = (dispcnt & 0x20u) != 0u ? 0x1Fu : 0x0Fu, stride = (dispcnt & 0x20u) != 0u ? 512u : 256u;
			at = (tile & maskX) * 0x10u + (tile & ~maskX) * 0x80u + uint(ty) * stride + uint(tx) * 2u;
		}
		uint c = memory16(base + (at & mask));
		return (c & 0x8000u) != 0u && (a2 >> 12) != 0u ? c : 0u;
	}
	bool color256 = (a0 & 0x2000u) != 0u;
	uint bytesPerTile = color256 ? 64u : 32u, offset;
	if ((dispcnt & 0x10u) != 0u) {
		offset = tile * (32u << ((dispcnt >> 20) & 3u)) + uint((ty / 8) * (w / 8) + tx / 8) * bytesPerTile;
	} else {
		offset = ((tile + uint(ty / 8) * 32u + uint(tx / 8) * (color256 ? 2u : 1u)) & 0x3FFu) * 32u;
	}
	uint index;
	if (color256) {
		index = memory8(base + ((offset + uint(ty & 7) * 8u + uint(tx & 7)) & mask));
	} else {
		uint pair = memory8(base + ((offset + uint(ty & 7) * 4u + uint(tx & 7) / 2u) & mask));
		index = (tx & 1) != 0 ? pair >> 4 : pair & 15u;
	}
	if (index == 0u) {
		return 0u;
	}
	uint c;
	if (color256) {
		c = (dispcnt & 0x80000000u) != 0u ? memory16(0x108000u + uint(engine) * 0x2000u + ((a2 >> 12) * 256u + index) * 2u)
		                                  : row(engine, s.y, 544 + int(index));
	} else {
		c = row(engine, s.y, 544 + int((a2 >> 12) * 16u + index));
	}
	return (c & 0x7FFFu) | 0x8000u;
}
#endif

// a / b for a from 0 to a million and b from 1, exactly: by floats, which GPUs divide much faster than
// integers. The half keeps a multiple of b further from the next number down than floats round.
ivec2 divided(ivec2 a, int b) {
	return ivec2((vec2(a) + 0.5) / float(b));
}

// A screen's pixel: p in the shown picture before it turns, l at the layout's, o the layout's pixel there.
vec4 shade(bool onTop, ivec2 origin, int zoom, ivec2 p, ivec2 l, vec4 o) {
	ivec2 s = divided(l - origin, zoom);
	// The pixel's place on the screen at the render's resolution.
	ivec2 h = divided((p - origin * k.outScale) * k.scale, zoom * k.outScale);
	// The engine on this screen.
	uint lineA = texelFetch(info, ivec2(s.y, 192), 0).r;
	int engine = ((lineA & 0x400000u) != 0u) == onTop ? 0 : 1;
	uint line = engine == 0 ? lineA : texelFetch(info, ivec2(s.y, 385), 0).r;
	uint word = texelFetch(info, s + ivec2(0, 193 * engine), 0).r;
	if (((word >> 18) & 7u) == 0u) {
		return o;
	}
	uvec3 c;
#ifndef PLAIN
	uint source = (k.images & 32) != 0 ? texelFetch(sources, s + ivec2(0, 192 * engine), 0).r : 0u;
	if ((source & 0x80000000u) != 0u) {
		// A rotated or scaled BG or OBJ on top: sampled again, or the layer below where it doesn't show there.
		bool obj = (source & 0x20000u) != 0u;
		if (obj ? (k.images & (64 << engine)) == 0 || (row(engine, s.y, 801) >> 31) == 0u
		        : (k.images & (8 << engine)) == 0 || (row(engine, s.y, 256 + int((source >> 30) & 1u) * 16 + 6) >> 31) == 0u) {
			return o;
		}
		ivec2 sub = clamp(h - s * k.scale, ivec2(0), ivec2(k.scale - 1));
		uint px = obj ? objColor(engine, int(source & 127u), s, sub) : affineColor(engine, int((source >> 30) & 1u), s, sub);
		if ((px & 0x8000u) == 0u) {
			// Next to the layer, the pixel as it is (or the turned or scaled BG it's over); on it, the layer
			// below.
			if ((source & 0x10000u) != 0u) {
				int bg = int((word >> 25) & 1u);
				if ((word & 0x1000000u) == 0u || (k.images & (8 << engine)) == 0 || (row(engine, s.y, 256 + bg * 16 + 6) >> 31) == 0u) {
					return o;
				}
				uint under = affineColor(engine, bg, s, sub);
				if ((under & 0x8000u) == 0u) {
					return o;
				}
				px = under;
				word &= ~(7u << 18);
				word |= 1u << 18;
			}
			c = rgb(word);
		}
		if ((px & 0x8000u) != 0u) {
			uvec3 top = uvec3(px & 31u, (px >> 5) & 31u, (px >> 10) & 31u) << 1;
			uint op = (word >> 18) & 7u;
			if (op == 5u) {
				c = min((top * ((source >> 19) & 31u) + rgb(word) * ((source >> 24) & 31u)) >> 4, uvec3(63u));
			} else if (op == 3u || op == 4u) {
				c = brighten(top, line & 31u, op == 3u);
			} else {
				c = top;
			}
		}
	} else if ((source & (1u << 18)) != 0u) {
		c = captured(source, word, line, h - s * k.scale);
	} else
#endif
	if (engine == 0 && (line & 0x800000u) != 0u) {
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


vec4 screens() {
	// Where on the layout, before it turns, this pixel of the shown picture is.
	vec2 a = k.turns == 1 ? vec2(at.y, 1.0 - at.x) : k.turns == 2 ? 1.0 - at : k.turns == 3 ? vec2(1.0 - at.y, at.x) : at;
	ivec2 p = clamp(ivec2(a * vec2(k.size * k.outScale)), ivec2(0), k.size * k.outScale - 1);
	ivec2 l = divided(p, k.outScale);
	vec4 o = vec4(texelFetch(layout2d, l, 0).rgb, 1.0);
	bool inTop = k.top.x >= 0 && all(greaterThanEqual(l, k.top)) && all(lessThan(l, k.top + ivec2(256, 192) * k.topZoom));
	bool inBottom = k.bottom.x >= 0 && all(greaterThanEqual(l, k.bottom)) && all(lessThan(l, k.bottom + ivec2(256, 192) * k.bottomZoom));
	bool onTop = inTop && (!inBottom || k.topZoom <= k.bottomZoom);
	ivec2 origin = onTop ? k.top : k.bottom;
	int zoom = onTop ? k.topZoom : k.bottomZoom;
	if (!onTop && !inBottom) {
		if (k.copy.x < 0 || any(lessThan(l, k.copy)) || any(greaterThanEqual(l, k.copy + ivec2(256, 192) * k.copyZoom))) {
			// The space around the screens.
			return (k.images & 1) != 0 ? vec4(texture(background, at).rgb, 1.0) : o;
		}
		onTop = k.copyIsTop != 0;
		origin = k.copy;
		zoom = k.copyZoom;
	}
	vec4 c = shade(onTop, origin, zoom, p, l, o);
	if (inTop && inBottom && k.insetAlpha < 256) {
		// A see-through inset: the large screen under it too, its layout pixels from under.
		ivec2 largeAt = onTop ? k.bottom : k.top;
		int largeZoom = onTop ? k.bottomZoom : k.topZoom;
		vec4 below = vec4(texelFetch(under, l - origin, 0).rgb, 1.0);
		vec4 large = shade(!onTop, largeAt, largeZoom, p, l, below);
		c = mix(large, c, float(k.insetAlpha) / 256.0);
	}
	return c;
}

void main() {
	o = screens();
	if ((k.images & 2) != 0) {
		vec4 v = texture(overlay, at);
		o = vec4(mix(o.rgb, v.rgb, v.a), 1.0);
	}
}
