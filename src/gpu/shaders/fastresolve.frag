#version 450
#extension GL_GOOGLE_include_directive : require
// The Fast mode's color target as the render's pixels (ds.glsl's words) for finish.frag and the rest:
// color and alpha alone, nothing under them.

#include "ds.glsl"

layout(set = 0, binding = 0) uniform sampler2D color;
layout(location = 0) out uvec4 o;

void main() {
	vec4 c = texelFetch(color, ivec2(gl_FragCoord.xy), 0);
	uvec3 rgb = uvec3(round(c.rgb * 63.0));
	o = uvec4(packColor(rgb, uint(round(c.a * 31.0))), 0u, COVERED, 0u);
}
