#version 450
// The game's frame onto the display, its jaggies smoothed (the user, 25 December: "fix the jaggies in God of War and
// God of War II"): FXAA's console variant (four diagonal neighbours, then two or four taps along the edge, no loops),
// worked out in the frame's own texels while it is enlarged to the display. The 3D scenes' 2 samples a pixel smooth
// the geometry's edges; this smooths what they can't (alpha-tested hair, leaves and grilles, the steps the 720x408
// scenes' enlarging makes). Away from the edges the picture is sharpened a little (the bilinear enlarging's softness),
// kept within its neighbours' range so it makes no halos. pc.size: the texture's width and height, and their
// reciprocals; pc.opt.x the edge threshold, .y its minimum, .z FXAA's sharpness, .w the sharpening.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_frame;
layout(push_constant) uniform Push { vec4 size; vec4 opt; } pc;

float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }

void main()
{
	vec2 r = pc.size.zw;
	vec3 m = texture(u_frame, v_uv).rgb;
	vec3 cnw = texture(u_frame, v_uv + vec2(-0.5, -0.5) * r).rgb;
	vec3 csw = texture(u_frame, v_uv + vec2(-0.5, 0.5) * r).rgb;
	vec3 cne = texture(u_frame, v_uv + vec2(0.5, -0.5) * r).rgb;
	vec3 cse = texture(u_frame, v_uv + vec2(0.5, 0.5) * r).rgb;
	float lnw = luma(cnw), lsw = luma(csw), lne = luma(cne), lse = luma(cse);
	float lm = luma(m);
	float lmax = max(max(lnw, lsw), max(lne, lse));
	float lmin = min(min(lnw, lsw), min(lne, lse));
	float range = max(lmax, lm) - min(lmin, lm);
	float edge = step(max(pc.opt.y, lmax * pc.opt.x), range); // 1 on an edge, else 0

	float swne = lsw - lne, senw = lse - lnw;
	vec2 dir = vec2(swne + senw, swne - senw);
	vec2 d1 = dir / max(length(dir), 1e-5);
	vec3 n1 = texture(u_frame, v_uv - d1 * r * 0.5).rgb;
	vec3 p1 = texture(u_frame, v_uv + d1 * r * 0.5).rgb;
	float c = max(min(abs(d1.x), abs(d1.y)) * pc.opt.z, 1e-5);
	vec2 d2 = clamp(d1 / c, -2.0, 2.0);
	vec3 n2 = texture(u_frame, v_uv - d2 * r * 2.0).rgb;
	vec3 p2 = texture(u_frame, v_uv + d2 * r * 2.0).rgb;
	vec3 a = n1 + p1;
	vec3 b = (n2 + p2) * 0.25 + a * 0.25;
	float lb = luma(b);
	// the four taps cross into another edge: the two near ones alone
	float two = max(step(lb, lmin - 1e-4), step(lmax + 1e-4, lb));
	vec3 aa = mix(b, a * 0.5, two);
	// away from the edges: sharpened by the difference from the neighbours' mean, within their range
	vec3 lo = min(min(min(cnw, csw), min(cne, cse)), m), hi = max(max(max(cnw, csw), max(cne, cse)), m);
	vec3 sharp = clamp(m + (m - (cnw + csw + cne + cse) * 0.25) * pc.opt.w, lo, hi);
	o_color = vec4(mix(sharp, aa, edge), 1.0);
}
