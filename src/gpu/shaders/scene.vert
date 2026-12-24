#version 450
// A corner of one line of one of gpu.c's polygons: two triangles over the pixels lines.frag found the
// polygon covers on it, four corners to a line, with what polygon.glsl reads of it.

layout(set = 0, binding = 2) uniform usampler2D lines0;
layout(set = 0, binding = 3) uniform usampler2D lines1;
layout(set = 0, binding = 4) uniform usampler2D lines2;
// polygon.glsl's
layout(push_constant) uniform Constants {
	uvec4 toon[4];
	uint disp3dcnt;
	uint alphaRef;
	int scale;
	uint lines;
	int texScale;
} k;

// What polygon.glsl reads, as it has it.
layout(location = 0) flat out uvec4 vPoly;
layout(location = 1) flat out vec4 vLeftA;
layout(location = 2) flat out vec3 vLeftB;
layout(location = 3) flat out vec4 vRightA;
layout(location = 4) flat out vec3 vRightB;
layout(location = 5) flat out uvec2 vEdges;

void main() {
	int corner = gl_VertexIndex & 3;
	int row = gl_VertexIndex >> 2;
	ivec2 at0 = ivec2((row & 1023) * 2, row >> 10), at1 = at0 + ivec2(1, 0);
	uvec4 a0 = texelFetch(lines0, at0, 0), b0 = texelFetch(lines0, at1, 0);
	int x0 = int(a0.x & 0xFFFFu), x1 = int(a0.x >> 16), y = int(a0.y);
	// Corners 0 to 3: top left, bottom left, bottom right, top right. A line with no pixels has all four at
	// one place.
	bool toRight = corner >= 2, below = corner == 1 || corner == 2;
	vec2 at = vec2(toRight ? x1 : x0, below && x1 > x0 ? y + 1 : y);
	gl_Position = vec4(at / vec2(128.0 * float(k.scale), 96.0 * float(k.scale)) - 1.0, 0.5, 1.0);
	vPoly = uvec4(a0.w, b0.x, a0.z, b0.y);
	vEdges = b0.zw;
	vLeftA = uintBitsToFloat(texelFetch(lines1, at0, 0));
	vLeftB = uintBitsToFloat(texelFetch(lines1, at1, 0).xyz);
	vRightA = uintBitsToFloat(texelFetch(lines2, at0, 0));
	vRightB = uintBitsToFloat(texelFetch(lines2, at1, 0).xyz);
}
