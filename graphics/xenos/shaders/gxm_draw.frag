#version 450
// GoW's fragment programs (the Android port's translations of them; gxm_soft.c's fragment kinds):
//   z 0: the vertex colour times the texture (a white one for untextured draws); with y set, the colour multiplied by its
//        alpha (GoW's textured programs blended ONE, 1 - SA do so themselves: its font is white, shaped by alpha)
//   z 1: the models' gloss: rgb = T.a (c.rgb T.rgb + c.a), alpha T.a (the vertex colour's alpha is the specular)
//   z 2: the fades: alpha = clamp(1 - c.a T.a), rgb = c.rgb T.rgb alpha
// The alpha test (x the reference, -1 none) on that alpha: w 0 discards alpha <= x (the PS2's GREATER), w 1 alpha < x
// (the fragment program's own >=), w 2 alpha >= x (the second pass of a model drawn in two: its translucent part).
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_texture;
layout(push_constant) uniform Push { vec4 alpha_ref; } pc;

void main()
{
	vec4 t = texture(u_texture, v_uv);
	vec4 c = v_color * t;
	if (pc.alpha_ref.z > 1.5) {
		float a = clamp(1.0 - c.a, 0.0, 1.0);
		c = vec4(c.rgb * a, a);
	} else if (pc.alpha_ref.z > 0.5) {
		c = vec4(t.a * (v_color.rgb * t.rgb + vec3(v_color.a, v_color.a, v_color.a)), t.a);
	}
	if (pc.alpha_ref.w > 1.5) {
		if (c.a >= pc.alpha_ref.x)
			discard;
	} else if (pc.alpha_ref.w > 0.5) {
		if (c.a < pc.alpha_ref.x)
			discard;
	} else if (c.a <= pc.alpha_ref.x) {
		discard;
	}
	if (pc.alpha_ref.y > 0.5 && pc.alpha_ref.z < 0.5)
		c = vec4(c.rgb * c.a, c.a);
	// (as the Vita's U8 output register: the PS2's scale leaves rgb up to 2, and an alpha over 1 turns 1 - SA negative)
	o_color = clamp(c, 0.0, 1.0);
}
