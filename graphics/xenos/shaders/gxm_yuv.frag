#version 450
// Bink's movie frames: luma and the two chroma planes, packed by the CPU into one texture (red luma, green Cr, blue
// Cb), combined as Bink's fragment program does by the constants it sets (the Android port's translation of it):
// rgb = consta.rgb * (y * yscale + cr * crc + cb * cbc + adj), alpha consta.a (consta fades the movie in and out). (Three samplers read the first one's texture on the console: the planes go in one.)
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_ycc;
layout(push_constant) uniform Push { vec4 yscale; vec4 crc; vec4 cbc; vec4 adj; vec4 consta; } pc;

void main()
{
	vec3 t = texture(u_ycc, v_uv).xyz;
	vec3 rgb = t.x * pc.yscale.xyz + t.y * pc.crc.xyz + t.z * pc.cbc.xyz + pc.adj.xyz;
	o_color = vec4(clamp(pc.consta.xyz * rgb, 0.0, 1.0), pc.consta.w);
}
