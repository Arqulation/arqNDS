#version 450
// One triangle over the whole target, for the passes that work out every pixel.
void main() {
	vec2 at = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	gl_Position = vec4(at * 2.0 - 1.0, 0.0, 1.0);
}
