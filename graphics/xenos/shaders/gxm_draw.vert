#version 450
// A GXM draw's vertex, already transformed by the CPU (runtime/vita/gxm_soft.c): clip-space position, colour, and
// texture coordinates.
layout(location = 0) in vec4 a_position;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec2 a_uv;
layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_uv;

void main()
{
	gl_Position = a_position;
	v_color = a_color;
	v_uv = a_uv;
}
