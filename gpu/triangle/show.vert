#version 450
// Corners come from the program, so the CPU check uses the very same numbers.
layout(push_constant) uniform P { vec2 p[3]; };
layout(location = 0) out vec3 c;
void main() { gl_Position = vec4(p[gl_VertexIndex], 0.0, 1.0); c = vec3(gl_VertexIndex == 0, gl_VertexIndex == 1, gl_VertexIndex == 2); }
