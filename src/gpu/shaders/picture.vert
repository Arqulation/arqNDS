#version 450
// One triangle over the whole target, with where each pixel is on it from the top left (0 to 1).
layout(location = 0) out vec2 at;

void main() {
	vec2 corner = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	at = corner;
	gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
