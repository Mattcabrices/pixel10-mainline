#version 450
// Three corners without a vertex buffer. Same numbers as in gpu-tri.c.
const vec2 p[3] = vec2[](vec2(-0.803, -0.707), vec2(0.853, -0.307), vec2(-0.207, 0.877));
void main() { gl_Position = vec4(p[gl_VertexIndex], 0.0, 1.0); }
