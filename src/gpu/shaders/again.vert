#version 450
// A corner of one of the picture's rectangles that gpu.c has picture.frag draw again over plainpicture.frag's:
// two triangles each, with where each pixel is on the whole picture from its top left (0 to 1), as
// picture.vert gives it.

// A rectangle a texel: its left and top on the layout before it turns (16 bits each), then its right and
// bottom.
layout(set = 0, binding = 11) uniform usampler2D rectangles;
// picture.glsl's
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

layout(location = 0) out vec2 at;

void main() {
	uvec2 r = texelFetch(rectangles, ivec2(gl_VertexIndex / 6, 0), 0).rg;
	int corner = gl_VertexIndex % 6;
	bool toRight = corner == 2 || corner == 4 || corner == 5, below = corner == 1 || corner == 2 || corner == 4;
	uint x = toRight ? r.y : r.x, y = below ? r.y : r.x;
	vec2 a = vec2(float(x & 0xFFFFu), float(y >> 16)) / vec2(k.size);
	// The other way from picture.glsl's screens().
	at = k.turns == 1 ? vec2(1.0 - a.y, a.x) : k.turns == 2 ? 1.0 - a : k.turns == 3 ? vec2(a.y, 1.0 - a.x) : a;
	gl_Position = vec4(at * 2.0 - 1.0, 0.0, 1.0);
}
