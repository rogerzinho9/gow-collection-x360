#version 450
// A 1280x720 movie frame (runtime/vita/movie.c), its three planes in one 8-bit texture of 1280x1080: luma in the first
// 720 rows, under it Cr on the left and Cb on the right, 640x360 each. Combined as gxm_yuv.frag does. The coordinates
// stop half a texel inside each plane, so none bleeds into its neighbour.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_planes;
layout(push_constant) uniform Push { vec4 yscale; vec4 crc; vec4 cbc; vec4 adj; vec4 consta; } pc;

void main()
{
	vec2 p = clamp(v_uv, 0.0, 1.0);
	vec2 l = clamp(p * vec2(1280.0, 720.0), vec2(0.5), vec2(1279.5, 719.5));
	vec2 c = clamp(p * vec2(640.0, 360.0), vec2(0.5), vec2(639.5, 359.5)) + vec2(0.0, 720.0);
	const vec2 texel = vec2(1.0 / 1280.0, 1.0 / 1080.0);
	float y = texture(u_planes, l * texel).x;
	float cr = texture(u_planes, c * texel).x;
	float cb = texture(u_planes, (c + vec2(640.0, 0.0)) * texel).x;
	vec3 rgb = y * pc.yscale.xyz + cr * pc.crc.xyz + cb * pc.cbc.xyz + pc.adj.xyz;
	o_color = vec4(clamp(pc.consta.xyz * rgb, 0.0, 1.0), pc.consta.w);
}
