#version 450
// The Fast mode's render (its color target) as gpu3d.c's frame has it, RGB666 with alpha in bits 24-28,
// as finish.frag gives it, but with no edges, fog or anti-aliasing to add: at the console's resolution
// (each pixel the render's at the middle of its block), or at the render's own for the picture.

layout(set = 0, binding = 0) uniform sampler2D color;
layout(push_constant) uniform Constants {
	uvec4 edge;
	uint disp3dcnt;
	uint clearColor;
	uint rearDepth;
	uint fogColor;
	int scale;
	int span;
} k;

layout(location = 0) out uvec4 o;

void main() {
	vec4 c = texelFetch(color, ivec2(gl_FragCoord.xy) * k.scale + k.scale / 2, 0);
	uvec3 rgb = uvec3(round(c.rgb * 63.0));
	uint a = uint(round(c.a * 31.0));
	o = uvec4(rgb.r | rgb.g << 6 | rgb.b << 12 | a << 24, 0u, 0u, 0u);
}
