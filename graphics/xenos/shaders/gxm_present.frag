#version 450
// The game's frame onto the display while a movie plays: Catmull-Rom (bicubic) rather than bilinear, in nine bilinear
// fetches, then sharpened by its difference from the bilinear sample: the movie's 720x480 frame, enlarged to the
// display, keeps its edges. pc.size: the texture's width and height, and their reciprocals; pc.sharp.x the sharpening.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_frame;
layout(push_constant) uniform Push { vec4 size; vec4 sharp; } pc;

void main()
{
	vec2 p = v_uv * pc.size.xy;
	vec2 t1 = floor(p - 0.5) + 0.5;
	vec2 f = p - t1;
	vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
	vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
	vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
	vec2 w3 = f * f * (-0.5 + 0.5 * f);
	vec2 w12 = w1 + w2;
	vec2 t0 = (t1 - 1.0) * pc.size.zw;
	vec2 t3 = (t1 + 2.0) * pc.size.zw;
	vec2 t12 = (t1 + w2 / w12) * pc.size.zw;
	vec3 c = texture(u_frame, vec2(t0.x, t0.y)).rgb * w0.x * w0.y
		+ texture(u_frame, vec2(t12.x, t0.y)).rgb * w12.x * w0.y
		+ texture(u_frame, vec2(t3.x, t0.y)).rgb * w3.x * w0.y
		+ texture(u_frame, vec2(t0.x, t12.y)).rgb * w0.x * w12.y
		+ texture(u_frame, vec2(t12.x, t12.y)).rgb * w12.x * w12.y
		+ texture(u_frame, vec2(t3.x, t12.y)).rgb * w3.x * w12.y
		+ texture(u_frame, vec2(t0.x, t3.y)).rgb * w0.x * w3.y
		+ texture(u_frame, vec2(t12.x, t3.y)).rgb * w12.x * w3.y
		+ texture(u_frame, vec2(t3.x, t3.y)).rgb * w3.x * w3.y;
	vec3 b = texture(u_frame, v_uv).rgb;
	c = c + (c - b) * pc.sharp.x;
	o_color = vec4(clamp(c, 0.0, 1.0), 1.0);
}
