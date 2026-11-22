#version 450
// The vertex colour times the texture (a white one for untextured draws); pixels at or under the alpha reference are
// discarded, as GoW's alpha-tested fragment programs do (-1: no test). With y set, the colour is multiplied by its alpha:
// GoW's textured programs blended ONE, 1 - SA (premultiplied) do so themselves (its font is white, shaped by alpha).
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_texture;
layout(push_constant) uniform Push { vec4 alpha_ref; } pc;

void main()
{
	vec4 c = v_color * texture(u_texture, v_uv);
	if (c.a <= pc.alpha_ref.x)
		discard;
	if (pc.alpha_ref.y > 0.5)
		c.rgb *= c.a;
	o_color = c;
}
