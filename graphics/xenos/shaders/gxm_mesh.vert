#version 450
// GoW's vertex programs, as runtime/vita/gxm_soft.c's vertex_compute reads them, on the GPU: the game's vertices
// (converted once and cached in GPU memory) through its matrix, or skinned by two of 16 bones (weights w and 1 - w,
// row vectors) then the matrix; the texture coordinates through the skinned programs' transform; then the viewport.
layout(location = 0) in vec4 a_position;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_bone; // bone indices (x, y); the first bone's weight is a_position.w
layout(location = 4) in vec4 a_normal;
layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_uv;
layout(set = 0, binding = 0) uniform Mesh {
	vec4 m[4];     // the matrix's rows
	vec4 ucol;     // uniform colour
	vec4 flags;    // x matrix, y skinned, z flat (a screen pass: the far plane), w colour times alpha
	vec4 vp;       // clip x = x * vp.x + w * vp.y, clip y = y * vp.z + w * vp.w
	vec4 vz;       // clip z = z * vz.x + w * vz.y; flat: w * vz.z
	vec4 uvx[2];   // texture coordinate transform rows (skinned programs)
	vec4 uvs;      // then scaled by xy (a render target's texture is larger than the surface); z lit; w vertexcolor
	vec4 light[8]; // L0, L1 directions; C0, C1 colours; ambient; material; emissive; alpha factor, offset, K
	vec4 bones[64];
} u;

void main()
{
	vec4 p = a_position;
	vec4 c;
	vec3 n = a_normal.xyz;
	vec2 uv = a_uv;
	if (u.flags.y > 0.5) {
		vec4 q = vec4(p.xyz, 1.0);
		int b0 = int(a_bone.x) * 4;
		int b1 = int(a_bone.y) * 4;
		vec4 v0 = q.x * u.bones[b0] + q.y * u.bones[b0 + 1] + q.z * u.bones[b0 + 2] + q.w * u.bones[b0 + 3];
		vec4 v1 = q.x * u.bones[b1] + q.y * u.bones[b1 + 1] + q.z * u.bones[b1 + 2] + q.w * u.bones[b1 + 3];
		vec4 v = a_position.w * v0 + (1.0 - a_position.w) * v1;
		vec3 n0 = a_normal.x * u.bones[b0].xyz + a_normal.y * u.bones[b0 + 1].xyz + a_normal.z * u.bones[b0 + 2].xyz;
		vec3 n1 = a_normal.x * u.bones[b1].xyz + a_normal.y * u.bones[b1 + 1].xyz + a_normal.z * u.bones[b1 + 2].xyz;
		n = a_position.w * n0 + (1.0 - a_position.w) * n1;
		c = v;
		if (u.flags.x > 0.5)
			c = v.x * u.m[0] + v.y * u.m[1] + v.z * u.m[2] + v.w * u.m[3];
		vec3 t = vec3(a_uv, 1.0);
		uv = vec2(dot(t, u.uvx[0].xyz), dot(t, u.uvx[1].xyz));
	} else {
		c = p;
		if (u.flags.x > 0.5)
			c = vec4(dot(u.m[0], p), dot(u.m[1], p), dot(u.m[2], p), dot(u.m[3], p));
	}
	float w = c.w;
	float z = u.flags.z > 0.5 ? w * u.vz.z : c.z * u.vz.x + w * u.vz.y;
	gl_Position = vec4(c.x * u.vp.x + w * u.vp.y, c.y * u.vp.z + w * u.vp.w, z, w);
	vec4 col;
	if (u.uvs.z > 0.5) {
		/* GoW's lit programs, as the Android port's translations of them compute (vertex colour c, a normalized byte
		 * at the PS2's scale): rgb = min(2, M (2 (max(n.L0, 0) C0 + max(n.L1, 0) C1) + A) c + E),
		 * a = min(1, c.a k + e) (k specular.w, e emissive.w) */
		vec3 nn = normalize(n + vec3(0.0, 0.0, 1e-6));
		vec3 diffuse = max(dot(nn, u.light[0].xyz), 0.0) * u.light[2].rgb + max(dot(nn, u.light[1].xyz), 0.0) * u.light[3].rgb;
		/* light[7].w: 1 with input.vertexcolor; 0.5 without (those programs compute M (diffuse + A / 2)) */
		col = vec4(min(u.light[5].rgb * (2.0 * diffuse + u.light[4].rgb) * (a_color.rgb * u.light[7].w) + u.light[6].rgb, vec3(2.0)),
			min(a_color.a * u.light[7].x + u.light[7].y, 1.0));
		if (u.light[0].w < -100.0) /* diagnostics: the normal as a colour */
			col = vec4(nn * 0.5 + 0.5, 0.0); /* (alpha 0: the gloss pixel shader adds it) */
		else if (u.light[7].z > 0.5) {
			/* with input.vertexcolor the alpha is the specular: min(1, (A.w M.w + M.w / 4 (C0.w max(n.H0 s + 1 - s, 0)
			 * + C1.w max(n.H1 s + 1 - s, 0))) c.a + E.w), H the half vectors to a viewer down z, s g_specular.x */
			vec3 h0 = normalize(u.light[0].xyz + vec3(0.0, 0.0, 1.0));
			vec3 h1 = normalize(u.light[1].xyz + vec3(0.0, 0.0, 1.0));
			float s = u.light[0].w;
			float sp = u.light[2].w * max(dot(nn, h0) * s + 1.0 - s, 0.0) + u.light[3].w * max(dot(nn, h1) * s + 1.0 - s, 0.0);
			col = vec4(col.rgb, min((u.light[4].w * u.light[5].w + 0.25 * u.light[5].w * sp) * a_color.a + u.light[6].w, 1.0));
		}
	} else {
		col = a_color * u.ucol;
		if (u.uvs.w > 0.5) /* input.vertexcolor: rgb min(2, K M c + E), a min(1, c.a A + e) (gxm_soft.c vcolor_terms) */
			col = vec4(min(u.light[7].z * u.light[5].rgb * a_color.rgb + u.light[6].rgb, vec3(2.0)),
				min(a_color.a * u.light[7].x + u.light[7].y, 1.0));
	}
	if (u.flags.w > 0.5)
		col = vec4(col.rgb * col.a, col.a);
	v_color = clamp(col, 0.0, 2.0); /* up to 2: the colour brightens the texture, as the game's programs allow */
	v_uv = uv * u.uvs.xy;
}
