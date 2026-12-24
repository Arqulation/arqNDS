// What the shaders share: a pixel of the render as two words, which the polygons read and write
// (framebuffer fetch) so that each follows the 3D engine's rules as gpu3d.c's renderer does.
//
// The first word is the color, red, green and blue at 6 bits from bit 0 and alpha at 5 from bit 18;
// then flags: drawn by a translucent polygon (23), fogged (24), on an opaque polygon's edge (25); and
// the translucent polygon's ID at bits 26-31, which only counts with flag 23. The second word is the
// depth (24 bits), the opaque polygon's ID at bits 24-29, and bit 30 marks a shadow polygon's mask.
//
// For anti-aliasing (DISP3DCNT bit 4), as gpu3d.c's coverage, below and belowDepth: the third word is
// the layer under an opaque polygon's edge pixel, color and alpha as in the first, and at bits 24-28
// how much of the pixel the polygon covers (31 all of it); the fourth, that layer's depth.

const uint F_TRANS = 1u << 23;
const uint F_FOG = 1u << 24;
const uint F_EDGE = 1u << 25;
const uint F_SHADOW = 1u << 30;
// The third word of a pixel no edge covers in part.
const uint COVERED = 31u << 24;

// A polygon on one of its lines, as scene.vert gives it to polygon.glsl: its mode in bits 0 and 1, alpha
// from bit 4, ID from bit 10 and texture's repeats, flips and size at bits 16 to 25 (as the texture
// parameters have them); the depth test for equal, fog, and depth written by translucent pixels.
const uint P_EQUAL = 1u << 2;
const uint P_FOG = 1u << 3;
const uint P_DEPTH = 1u << 9;
// Its top or bottom line; textured; W-buffered; translucent by its alpha or its texture's format.
const uint P_ENDS = 1u << 26;
const uint P_TEXTURED = 1u << 27;
const uint P_WBUFFER = 1u << 28;
const uint P_TRANSLUCENT = 1u << 29;
// The left and the right edge pass more than a pixel on the line.
const uint P_LEFT_RUN = 1u << 30;
const uint P_RIGHT_RUN = 1u << 31;

// Two signed numbers in a word.
uint pack16(int low, int high) {
	return (uint(low) & 0xFFFFu) | uint(high) << 16;
}

int low16(uint w) {
	return int(w << 16) >> 16;
}

int high16(uint w) {
	return int(w) >> 16;
}

// A 24-bit depth as the depth target has it, exactly: a float from 0 to just under 1.
float depthOf(uint depth) {
	return float(depth & 0xFFFFFFu) * (1.0 / 16777216.0);
}

// The 5-bit to 6-bit expansion: X*2+(X+31)/32 (gpu3d.c's expand).
uint expand5(uint c) {
	return c * 2u + (c + 31u) / 32u;
}

uvec3 expandColor(uint c) {
	return uvec3(expand5(c & 31u), expand5((c >> 5) & 31u), expand5((c >> 10) & 31u));
}

uint packColor(uvec3 c, uint a) {
	return c.r | c.g << 6 | c.b << 12 | a << 18;
}

// A 16-bit word of a table kept two to a word in uvec4s.
uint half16(uvec4 words[4], uint i) {
	return (words[i >> 3][(i >> 1) & 3u] >> ((i & 1u) * 16u)) & 0xFFFFu;
}
