// What picture.frag and capture.frag share: the 2D engines' colors (RGB666) and the 3D drawn at the
// render's resolution where video.h's video2dKeep3dInfo words say it's on top. The shader including it
// has frame0 and frame1, the two 3D frames (gpu3d.c's buffers) at the render's resolution, RGB666 with
// alpha in bits 24-28.

uvec3 rgb(uint c) {
	return uvec3(c & 63u, (c >> 6) & 63u, (c >> 12) & 63u);
}

// video2d.c's brighten4: up towards white, or down towards black, by y sixteenths.
uvec3 brighten(uvec3 c, uint y, bool up) {
	return up ? c + (((uvec3(63u) - c) * y) >> 4) : c - ((c * y) >> 4);
}

// The pixel whose word is word, on the line whose word is line, with the 3D on top at h, its place on
// the screen at the render's resolution (scale times the console's): the 3D pixel as it is, blended by
// its alpha over the layer below, or brightened or darkened by BLDY, as video2d.c's compose works it.
// Where the 3D at the render's resolution has no pixel, the layer below shows.
uvec3 over3d(uint word, uint line, ivec2 h, int scale) {
	uint op = (word >> 18) & 7u;
	int x = h.x + int((line >> 12) & 511u) * scale;
	x -= x >= 512 * scale ? 512 * scale : 0;
	uvec3 c = rgb(word);
	if (x < 256 * scale) {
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
	return c;
}
