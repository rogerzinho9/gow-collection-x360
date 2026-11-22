#version 450
// GoW's fog factor (Fog.psp2fx, as the Android port's translation computes it): the scene's depth, resolved into a
// D24S8 texture (a fetch gives it in red, as Xenos's 0..1 of z' = (z + 1) / 2, gxm_gpu_draw_mesh), sampled twice a
// pixel apart; each sample f = p.w where nothing was drawn (the far plane), else clamp((z - p.x) p.y, 0, 1) times the
// vertex colour's alpha; their mean in every channel. p is g_fogparameters; off.xy the two samples' u offsets, off.z
// their v offset, in texture coordinates.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_depth;
layout(push_constant) uniform Push { vec4 p; vec4 off; } pc;

void main()
{
	float z0 = 2.0 * texture(u_depth, v_uv + vec2(pc.off.x, pc.off.z)).x - 1.0;
	float z1 = 2.0 * texture(u_depth, v_uv + vec2(pc.off.y, pc.off.z)).x - 1.0;
	float f0 = clamp((z0 - pc.p.x) * pc.p.y, 0.0, 1.0) * v_color.a;
	float f1 = clamp((z1 - pc.p.x) * pc.p.y, 0.0, 1.0) * v_color.a;
	if (z0 >= 0.99999)
		f0 = pc.p.w;
	if (z1 >= 0.99999)
		f1 = pc.p.w;
	float f = 0.5 * (f0 + f1);
	o_color = vec4(f, f, f, f);
}
