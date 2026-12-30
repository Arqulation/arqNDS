#version 450
#extension GL_GOOGLE_include_directive : require
// A line of one of gpu.c's polygons, worked out once for scene.vert's corners of it: the pixels the
// polygon covers on the line, as gpu3d.c's drawPolygon finds them. Where its edges cross the line (rounded
// half up, with x-major edges covering what they pass on the line), less the right pixel for "small"
// polygons and for a vertical right edge; and the color, texture coordinates and depth where the line
// meets the left and right edges, which polygon.glsl takes across the span.
//
// Two pixels a line, 1024 lines a row, and at a scale above 1 that many lines for each 1x line in gpu.c's
// list (which leaves out the bottom line of "small" polygons). The rules are the same on the finer
// grid, with the vertices at their pixels' top left corners: the edges cross each of its lines, and
// what the 3D engine adds past them (the right pixel, the bottom line) is a whole 1x pixel.

#include "ds.glsl"

// gpu.c's polygons (struct Shape, two words each), then their corners (struct Point, two words each),
// then the list of lines (the polygon from bit 8 and the 1x line, four to a word): words of four, as
// two texels each, 1024 words a row.
layout(set = 0, binding = 2) uniform usampler2D data;
// The toon table, DISP3DCNT, the alpha test's reference, the scale, where the lines start and the
// textures' scale (polygon.glsl's).
layout(push_constant) uniform Constants {
	uvec4 toon[4];
	uint disp3dcnt;
	uint alphaRef;
	int scale;
	uint lines;
	int texScale;
} k;

// What scene.vert reads. The first pixel: the first pixel covered and the one past the last, the line, the
// left and right edges' x and the polygon in bits; and depth, 1/W, red and green on the left edge, then on
// the right. The second: the texture's place, the least depth and the edges for
// anti-aliasing; and the same for blue and the texture coordinates.
layout(location = 0) out uvec4 o0;
layout(location = 1) out uvec4 o1;
layout(location = 2) out uvec4 o2;

// A corner: its position on the grid, its depth above the polygon's least, its 1/W, and its color and
// texture coordinates times 1/W.
struct Point {
	int x, y;
	float depth, iw, r, g, b, s, t;
};

// Where an edge crosses the line (rounded, and exactly), whether the edge is vertical, the pixels it
// passes on the line where it's x-major, and its values there.
struct Span {
	int x;
	bool vertical;
	float depth, iw, r, g, b, s, t;
	float ex;
	int runMin, runMax;
};

uvec4 word(uint i) {
	ivec2 at = ivec2(int(i & 1023u) * 2, int(i >> 10));
	return uvec4(texelFetch(data, at, 0).xy, texelFetch(data, at + ivec2(1, 0), 0).xy);
}

Point point(uint at) {
	uvec4 a = word(at), b = word(at + 1u);
	Point p;
	p.x = (int(a.x << 16) >> 16) * k.scale;
	p.y = (int(a.x) >> 16) * k.scale;
	p.depth = uintBitsToFloat(a.y);
	p.iw = uintBitsToFloat(a.z);
	p.r = uintBitsToFloat(a.w);
	p.g = uintBitsToFloat(b.x);
	p.b = uintBitsToFloat(b.y);
	p.s = uintBitsToFloat(b.z);
	p.t = uintBitsToFloat(b.w);
	return p;
}

// floor(a / b) for b above 0, exactly: by floats, which some GPUs divide much faster than integers,
// then corrected by the remainder. The quotient here is at most the scaled screen's width, so the float
// one is within 1 of it.
int floorDiv(int a, int b) {
	int q = int(floor(float(a) / float(b)));
	int r = a - q * b;
	return r < 0 ? q - 1 : r >= b ? q + 1 : q;
}

// x + dx * m / dy rounded half up, exactly (gpu3d.c's (int) (x + dx * f + 0.5) in doubles).
int crossing(int x, int dx, int m, int dy) {
	if (dy < 0) {
		dy = -dy;
		m = -m;
	}
	return x + floorDiv(2 * dx * m + dy, 2 * dy);
}

// gpu3d.c's edgeAt: the edge from a to b where it crosses line y (a alone where they're the same).
Span spanAt(Point a, Point b, int y) {
	int dy = b.y - a.y;
	float f = dy != 0 ? float(y - a.y) / float(dy) : 0.0;
	Span s;
	s.x = dy != 0 ? crossing(a.x, b.x - a.x, y - a.y, dy) : a.x;
	s.vertical = false;
	s.ex = float(a.x) + float(b.x - a.x) * f;
	s.runMin = 0;
	s.runMax = -1;
	s.depth = a.depth + (b.depth - a.depth) * f;
	s.iw = a.iw + (b.iw - a.iw) * f;
	s.r = a.r + (b.r - a.r) * f;
	s.g = a.g + (b.g - a.g) * f;
	s.b = a.b + (b.b - a.b) * f;
	s.s = a.s + (b.s - a.s) * f;
	s.t = a.t + (b.t - a.t) * f;
	return s;
}

// The spans found so far on the line: the first that is furthest left and the first furthest right.
Span left, right;
bool found = false;

void add(Span s) {
	if (!found) {
		left = s;
		right = s;
		found = true;
		return;
	}
	if (s.x < left.x) {
		left = s;
	}
	if (s.x > right.x) {
		right = s;
	}
}

void main() {
	int N = k.scale;
	ivec2 pixel = ivec2(gl_FragCoord.xy);
	int row = pixel.y * 1024 + (pixel.x >> 1);
	int entry = row / N;
	uint line = word(k.lines + uint(entry >> 2))[entry & 3];
	uint polygon = line >> 8;
	int y = int(line & 255u) * N + (row - entry * N);
	uvec4 shape = word(polygon * 2u), more = word(polygon * 2u + 1u);
	uint info = shape.w;
	int n = int(info & 15u);
	bool small = (info & 32u) != 0u, isLine = (info & 64u) != 0u;
	uint first = info >> 8;
	int minY = int(more.x), maxY = int(more.y);
	// The finer lines of the bottom 1x line all have its span.
	int ey = min(y, maxY * N);
	int coverMin = 1 << 30, coverMax = -(1 << 30);
	Point p0 = point(first);
	Point a = p0;
	for (int i = 0; i < n; ++i) {
		Point b = i + 1 < n ? point(first + uint(2 * (i + 1))) : p0;
		int y0 = min(a.y, b.y), y1 = max(a.y, b.y);
		if (ey >= y0 && ey <= y1) {
			int dx = b.x - a.x, dy = b.y - a.y;
			int runMin = 0, runMax = -1;
			// An edge moving more than a pixel a line covers every pixel it passes on the line. A line
			// polygon has nothing between its edges, so on the finer grid it covers what it passes over
			// the last N lines, to stay a whole 1x pixel thick (on the bottom 1x line's finer lines too,
			// which taper its end).
			int from = isLine ? max(y - N + 1, y0) : ey, to = min((isLine ? y : ey) + 1, y1);
			if (dy != 0 && abs(dx) > abs(dy) && from < to) {
				bool down = a.y < b.y;
				int lx = down ? a.x : b.x, ly = down ? a.y : b.y;
				int c0 = crossing(lx, down ? dx : -dx, from - ly, down ? dy : -dy);
				int c1 = crossing(lx, down ? dx : -dx, to - ly, down ? dy : -dy);
				coverMin = min(coverMin, min(c0, c1));
				coverMax = max(coverMax, max(c0, c1));
				runMin = min(c0, c1);
				runMax = max(c0, c1);
			}
			if (y0 == y1) {
				add(spanAt(a, a, ey));
				add(spanAt(b, b, ey));
			} else {
				Span s = spanAt(a, b, ey);
				s.vertical = a.x == b.x;
				s.runMin = runMin;
				s.runMax = runMax;
				add(s);
			}
		}
		a = b;
	}
	int x0 = 0, x1 = 0;
	float rightEx = 0.0;
	if (found) {
		int lx = min(left.x, coverMin), rx = max(right.x, coverMax);
		bool shorter = !isLine && (small || (right.vertical && rx == right.x)) && rx > lx;
		// gpu3d.c's: with anti-aliasing, an opaque polygon's left edge starts at the pixel it crosses.
		int mode = int((shape.x >> 4) & 3u);
		bool wire = ((shape.x >> 16) & 31u) == 0u;
		bool edgeAa = (k.disp3dcnt & 0x10u) != 0u && more.w == 0u && !wire && mode != 3 && left.runMax < left.runMin;
		if (edgeAa && !left.vertical) {
			lx = min(lx, int(floor(left.ex)));
		}
		// gpu3d.c's: a line segment whose sides are one edge is a pixel (of 1x) wide, covered as a left edge.
		rightEx = right.ex;
		if (edgeAa && isLine && minY < maxY && right.runMax < right.runMin && abs(right.ex - left.ex) < 0.01) {
			rx = lx;
			rightEx = left.ex + float(N);
		}
		rx = shorter ? rx - 1 : rx + N - 1;
		x0 = max(lx, 0);
		x1 = max(min(rx, 256 * N - 1) + 1, x0);
	} else {
		left = Span(0, false, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, -1);
		right = left;
	}
	uint attr = shape.x;
	bool leftRun = left.runMin <= left.runMax, rightRun = right.runMin <= right.runMax;
	uint poly = ((attr >> 4) & 3u) | ((attr >> 16) & 31u) << 4 | ((attr >> 24) & 63u) << 10 | (shape.y & (0x3FFu << 16));
	poly |= ((attr & (1u << 14)) != 0u ? P_EQUAL : 0u) | ((attr & (1u << 15)) != 0u ? P_FOG : 0u) | ((attr & (1u << 11)) != 0u ? P_DEPTH : 0u);
	poly |= (y < minY * N + N || y >= maxY * N ? P_ENDS : 0u) | ((info & 16u) != 0u ? P_TEXTURED : 0u) | ((info & 128u) != 0u ? P_WBUFFER : 0u) | (more.w != 0u ? P_TRANSLUCENT : 0u);
	poly |= (leftRun ? P_LEFT_RUN : 0u) | (rightRun ? P_RIGHT_RUN : 0u);
	uvec2 edges = uvec2(leftRun ? pack16(left.runMin, left.runMax) : floatBitsToUint(left.ex), rightRun ? pack16(right.runMin, right.runMax) : floatBitsToUint(rightEx));
	if ((pixel.x & 1) == 0) {
		o0 = uvec4(pack16(x0, x1), uint(y), pack16(left.x, right.x), poly);
		o1 = floatBitsToUint(vec4(left.depth, left.iw, left.r, left.g));
		o2 = floatBitsToUint(vec4(right.depth, right.iw, right.r, right.g));
	} else {
		o0 = uvec4(shape.z, more.z, edges);
		o1 = uvec4(floatBitsToUint(vec3(left.b, left.s, left.t)), 0u);
		o2 = uvec4(floatBitsToUint(vec3(right.b, right.s, right.t)), 0u);
	}
}
