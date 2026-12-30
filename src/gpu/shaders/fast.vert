#version 450
// A corner of one triangle of one of gpu.c's polygons for the Fast mode (fast.frag): the polygon's own
// corners in a fan, drawn by the GPU's rasterizer, depth test and blending rather than line by line as
// the 3D engine does (scene.vert). The depth is taken across the triangle in a straight line, W too for
// W-buffered polygons, and the color and texture coordinates by 1/W. Every corner has a W of 1 here, so what
// goes to fast.frag is taken in straight lines as it is: noperspective would say the same, but GLES has it
// only as an extension, which Mali drivers lack.

// gpu.c's polygons (struct Shape, two words each), then their corners (struct Point, two words each),
// then the triangles (the polygon from bit 8, the fan's second corner in bits 0-7), four to a word. With bit 7
// set it's half of a strip one line high under the edge from the corner in bits 0-3 to the next, for a lower
// edge on the screen's last line (gpu.c's lowest); bit 6 says which half. All along it is as on the edge.
layout(set = 0, binding = 2) uniform usampler2D data;
layout(push_constant) uniform Constants {
	uvec4 toon[4];
	uint disp3dcnt;
	uint alphaRef;
	int scale;
	uint lines;
	int texScale;
} k;

// 1/W, then red, green and blue times 1/W; the texture coordinates times 1/W.
layout(location = 0) out vec4 vColor;
layout(location = 1) out vec2 vTex;
// The polygon's attributes, texture parameters and texture's place in the atlas.
layout(location = 2) flat out uvec4 vShape;

uvec4 word(uint i) {
	ivec2 at = ivec2(int(i & 1023u) * 2, int(i >> 10));
	return uvec4(texelFetch(data, at, 0).xy, texelFetch(data, at + ivec2(1, 0), 0).xy);
}

void main() {
	int corner = gl_VertexIndex % 3;
	int triangle = gl_VertexIndex / 3;
	uint entry = word(k.lines + uint(triangle >> 2))[triangle & 3];
	uint polygon = entry >> 8;
	int second = int(entry & 255u);
	uvec4 shape = word(polygon * 2u), more = word(polygon * 2u + 1u);
	uint info = shape.w;
	int index = corner == 0 ? 0 : corner == 1 ? second : second + 1;
	float below = 0.0;
	if ((second & 128) != 0) {
		// Its corners: 0 and 1 on the edge, 2 and 3 a line below them; the halves are 0 1 2 and 2 1 3.
		int part = (second & 64) != 0 ? (corner == 0 ? 2 : corner == 1 ? 1 : 3) : corner;
		int first = second & 15;
		index = (part & 1) == 0 ? first : first + 1 < int(info & 15u) ? first + 1 : 0;
		below = part >= 2 ? 1.0 : 0.0;
	}
	uint at = (info >> 8) + uint(2 * index);
	uvec4 a = word(at), b = word(at + 1u);
	float x = float(int(a.x << 16) >> 16), y = float(int(a.x) >> 16);
	float iw = uintBitsToFloat(a.z);
	float depth = (info & 128u) != 0u ? (iw > 0.0 ? min(1.0 / iw, 16777215.0) : 16777215.0) : float(more.z) + uintBitsToFloat(a.y);
	gl_Position = vec4(x / 128.0 - 1.0, (y + below) / 96.0 - 1.0, clamp(depth * (1.0 / 16777216.0), 0.0, 1.0), 1.0);
	vColor = vec4(iw, uintBitsToFloat(a.w), uintBitsToFloat(b.x), uintBitsToFloat(b.y));
	vTex = vec2(uintBitsToFloat(b.z), uintBitsToFloat(b.w));
	vShape = uvec4(shape.xyz, 0u);
}
