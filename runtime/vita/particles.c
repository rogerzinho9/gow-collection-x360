/* One particle, native: gow1_81118b58 / gow2_8114ebb4 (the same instructions in both games) with the functions it calls
 * for nearly every one: the values at the particle's age and the turned sprite (gow1_81117d78 / gow2_8114ddc8, its
 * culling 8111a158 / 8114fea0 and its vertices 811179ce / 8114da1e). Called by tools/recomp_hooks.py.
 *
 * God of War II's console log of 20 December has the main thread waiting up to 20 ms a frame for the Particle Thread in
 * scenes of only 300 meshes. A particle is about 600 instructions, nearly every number of it stored and read back one
 * float at a time, which on Xenon waits for the store each time. Here it stays in vector registers.
 *
 * What the original does, with r0 the system, r1 the particle's attributes, r2 the descriptor, r3 the registers (16
 * bytes each), s0 the time, [sp] the random state and [sp + 4] the output (vertex count; +8 the next vertex's address):
 *   descriptor +0x10: attribute i to register [i], whole; +0x20: only its w; +0x30 and +0x40: random values, the same;
 *   register 0's w under 0: not born, nothing to draw. Age = time - it; the frame before's = age - system +0xcc;
 *   +0x70 and +0x80: value kind and source register of 8 values; +0x50 and +0x60: where those go among the sprite's
 *   own registers (0 colour, 1 place and size, 2's w the angle, ...), whole and only w;
 *   +4: the sprite's kind, +8: its parameters in the registers.
 * A descriptor's 64 numbers are read once and kept as a plan. What isn't known here (two kinds of values, the other
 * sprites) is called as the original calls it; what doesn't fit goes to the original whole, before anything is written.
 *
 * The first calls run both and compare everything written (the sprites' corners to a few thousandths: the sine, the
 * cosine and the root are the vector unit's); a difference leaves the particles to the original. */
#include "vita_runtime.h"

#include <math.h>
#include <string.h>

#include "../../memory/guest_memory.h"
#include "xsdk/log.h"

typedef float V4 __attribute__((vector_size(16)));
typedef int32_t I4 __attribute__((vector_size(16)));
typedef uint8_t B16 __attribute__((vector_size(16)));
#define SHUF(a, b, i, j, k, l) __builtin_shuffle((V4)(a), (V4)(b), (I4){i, j, k, l})
#define SPLAT(a, i) SHUF(a, a, i, i, i, i)
#define ALL(x) ((V4){(x), (x), (x), (x)})

#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
#include <altivec.h>
#define VMX 1
typedef __vector float VF;
static const __vector unsigned char k_swap = {3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
static const V4 k_negz = {-0.f, -0.f, -0.f, -0.f};
#define MUL(a, b) ((V4)vec_madd((VF)(a), (VF)(b), (VF)k_negz))
#define MADD(a, b, c) ((V4)vec_madd((VF)(a), (VF)(b), (VF)(c))) /* a * b + c */
#define NMSUB(a, b, c) ((V4)vec_nmsub((VF)(a), (VF)(b), (VF)(c))) /* c - a * b */
#define TRUNC(a) ((V4)vec_trunc((VF)(a)))
#define FLOOR(a) ((V4)vec_floor((VF)(a)))
#define TOINT(a) ((I4)vec_cts((VF)(a), 0))
#define RSQRTE(a) ((V4)vec_rsqrte((VF)(a)))
#define PICK(no, yes, mask) ((V4)vec_sel((VF)(no), (VF)(yes), (__vector unsigned int)(mask)))
#define ALL_GT(a, b) vec_all_gt((VF)(a), (VF)(b))
#define ALL_LE(a, b) vec_all_le((VF)(a), (VF)(b))
static inline V4 ld(uint32_t a)
{
	const unsigned char *p = (const unsigned char *)G(a);
	__vector unsigned char v = vec_perm(vec_ld(0, p), vec_ld(15, p), vec_lvsl(0, p));
	return (V4)vec_perm(v, v, k_swap);
}
static inline I4 ld_raw(uint32_t a)
{
	const unsigned char *p = (const unsigned char *)G(a);
	return (I4)vec_perm(vec_ld(0, p), vec_ld(15, p), vec_lvsl(0, p));
}
static inline __vector unsigned int turned(uint32_t a, V4 v)
{
	__vector unsigned char s = vec_perm((__vector unsigned char)v, (__vector unsigned char)v, k_swap);
	return (__vector unsigned int)vec_perm(s, s, vec_lvsr(0, (const unsigned char *)G(a)));
}
static inline void st(uint32_t a, V4 v)
{
	__vector unsigned int s = turned(a, v);
	unsigned int *p = (unsigned int *)G(a);
	vec_ste(s, 0, p);
	vec_ste(s, 4, p);
	vec_ste(s, 8, p);
	vec_ste(s, 12, p);
}
static inline void st_w(uint32_t a, V4 v)
{
	vec_ste(turned(a, v), 12, (unsigned int *)G(a));
}
static inline V4 ld_host(const float *p) /* (one float, in all four) */
{
	__vector float v = vec_lde(0, p);
	v = vec_perm(v, v, vec_lvsl(0, p));
	return (V4)vec_splat(v, 0);
}
static inline bool same_bits(I4 d)
{
	return vec_all_eq((__vector unsigned int)d, vec_splat_u32(0));
}
#else
#define MUL(a, b) ((V4)(a) * (V4)(b))
#define MADD(a, b, c) ((V4)(a) * (V4)(b) + (V4)(c))
#define NMSUB(a, b, c) ((V4)(c) - (V4)(a) * (V4)(b))
static inline V4 lanes(V4 a, float (*f)(float))
{
	return (V4){f(a[0]), f(a[1]), f(a[2]), f(a[3])};
}
static inline float rsqrt_about(float x) /* (as rough as VMX's) */
{
	return (1.0f / sqrtf(x)) * 1.0002f;
}
#define TRUNC(a) lanes(a, truncf)
#define FLOOR(a) lanes(a, floorf)
#define TOINT(a) __builtin_convertvector((V4)(a), I4)
#define RSQRTE(a) lanes(a, rsqrt_about)
#define PICK(no, yes, mask) ((V4)(((I4)(no) & ~(I4)(mask)) | ((I4)(yes) & (I4)(mask))))
static inline bool all4(I4 m)
{
	return (m[0] & m[1] & m[2] & m[3]) != 0;
}
#define ALL_GT(a, b) all4((V4)(a) > (V4)(b))
#define ALL_LE(a, b) all4((V4)(a) <= (V4)(b))
static inline V4 ld(uint32_t a)
{
	union { uint32_t u[4]; V4 v; } x = {.u = {RD32(a), RD32(a + 4u), RD32(a + 8u), RD32(a + 12u)}};
	return x.v;
}
static inline I4 ld_raw(uint32_t a)
{
	return (I4)ld(a);
}
static inline void st(uint32_t a, V4 v)
{
	union { V4 v; uint32_t u[4]; } x = {.v = v};
	for (uint32_t k = 0; k < 4u; ++k)
		WR32(a + 4u * k, x.u[k]);
}
static inline void st_w(uint32_t a, V4 v)
{
	union { V4 v; uint32_t u[4]; } x = {.v = v};
	WR32(a + 12u, x.u[3]);
}
static inline V4 ld_host(const float *p)
{
	return ALL(*p);
}
static inline bool same_bits(I4 d)
{
	return !(d[0] | d[1] | d[2] | d[3]);
}
#endif

/* guest memory that can be used through one pointer each 16 bytes: no 16 MiB slice's edge in it */
static inline bool whole(uint32_t a, uint32_t size)
{
	return !(a & 3u) && (a & 0xffffffu) >= 16u && (a & 0xffffffu) + size <= 0xfffff0u;
}

/* ---- the plans ---- */
enum { REGS = 64, OWN = 34, FRAME = 0x498, OUT_AT = 0x20, OWN_AT = 0x224, QUAD = 3, NONE = 0xff };
typedef struct {
	I4 key[8]; /* the descriptor's +0x10 to +0x90, as they are in memory */
	uint8_t usable, quad;
	uint8_t copies, copy_w, randoms, random_whole, values, outs, whole, only_w;
	uint8_t from[16], to[16]; /* (the copies, then the only w ones) */
	uint8_t random[16];
	uint8_t kind[8], source[8];
	uint8_t own[16]; /* where out's go: the whole ones, then the only w ones */
	uint8_t colour, colour_w, place, place_w, angle; /* the quad's, among out */
} Plan;
enum { PLANS = 1024, NEAR = 256 };
static Plan g_plans[PLANS] __attribute__((aligned(128)));
static uint32_t g_plan_count, g_plan_lock;
static Plan *g_near[NEAR]; /* by the descriptor's address: the plan found there last */

static void plan_make(Plan *p, uint32_t desc)
{
#define D(at, i) ((int32_t)(int16_t)RD16(desc + (at) + 2u * (i)))
	bool ok = true;
	for (uint32_t i = 0; i < 8u; ++i)
		if (D(0x10u, i) >= 0) {
			ok &= D(0x10u, i) < REGS;
			p->from[p->copies] = (uint8_t)i;
			p->to[p->copies++] = (uint8_t)D(0x10u, i);
		}
	p->copy_w = p->copies;
	for (uint32_t i = 0; i < 8u; ++i)
		if (D(0x20u, i) >= 0) {
			ok &= D(0x20u, i) < REGS;
			p->from[p->copy_w] = (uint8_t)i;
			p->to[p->copy_w++] = (uint8_t)D(0x20u, i);
		}
	for (uint32_t i = 0; i < 16u; ++i) {
		if (D(0x30u, i) >= 0) {
			ok &= D(0x30u, i) < REGS;
			p->random[p->randoms++] = (uint8_t)D(0x30u, i);
		}
		if (i == 7u)
			p->random_whole = p->randoms;
	}
	for (uint32_t i = 0; i < 8u; ++i) {
		/* (kind k gives [k] values; 6, 7, 9, 10, 13 and 14 nothing, 15 the picture's corners) */
		static const uint8_t gives[20] = {1, 2, 1, 1, 1, 1, 0, 0, 1, 0, 0, 2, 2, 0, 0, 0, 1, 1, 1, 0xff};
		int32_t k = D(0x70u, i), s = D(0x80u, i);
		if (k < 0)
			continue;
		if (k >= 20 || gives[k] == 0xff || s < 0 || s >= REGS) {
			ok = false;
			break;
		}
		if (!gives[k] && k != 15)
			continue;
		p->kind[p->values] = (uint8_t)k;
		p->source[p->values++] = (uint8_t)s;
		p->outs += gives[k];
	}
	p->colour = p->colour_w = p->place = p->place_w = p->angle = NONE;
	for (uint32_t i = 0; i < 16u; ++i) {
		int32_t d = D(0x50u, i);
		if (d >= 0) {
			uint8_t n = p->only_w;
			ok &= d < OWN;
			p->own[p->only_w++] = (uint8_t)d;
			if (i < 8u) {
				if (d == 0)
					p->colour = p->colour_w = n;
				else if (d == 1)
					p->place = p->place_w = n;
			} else if (d == 0) {
				p->colour_w = n;
			} else if (d == 1) {
				p->place_w = n;
			}
			if (d == 2)
				p->angle = n;
		}
		if (i == 7u)
			p->whole = p->only_w;
	}
	p->quad = p->colour != NONE && p->place != NONE && p->angle != NONE;
	p->usable = ok && p->only_w <= p->outs;
#undef D
}

/* (read and compared one after the other: an array of them would be stored and read back) */
static inline bool plan_is(const Plan *p, uint32_t desc)
{
#define DIFFERS(i) (p->key[i] ^ ld_raw(desc + 0x10u + 16u * (i)))
	return same_bits(DIFFERS(0) | DIFFERS(1) | DIFFERS(2) | DIFFERS(3) | DIFFERS(4) | DIFFERS(5) | DIFFERS(6) | DIFFERS(7));
#undef DIFFERS
}

/* the plan for the descriptor, made if it is new; null when there are too many */
static __attribute__((noinline)) const Plan *plan_find(uint32_t desc)
{
	while (__atomic_exchange_n(&g_plan_lock, 1u, __ATOMIC_ACQUIRE))
		;
	Plan *p = 0;
	for (uint32_t i = 0; i < g_plan_count && !p; ++i)
		if (plan_is(&g_plans[i], desc))
			p = &g_plans[i];
	if (!p && g_plan_count < PLANS) {
		p = &g_plans[g_plan_count];
		for (uint32_t i = 0; i < 8u; ++i)
			p->key[i] = ld_raw(desc + 0x10u + 16u * i);
		plan_make(p, desc);
		if (++g_plan_count == PLANS)
			xsdk_log_write("gow: particles: %u plans, the rest to the original", (unsigned)PLANS);
	}
	if (p) /* (a plan is never changed after this) */
		__atomic_store_n(&g_near[(desc >> 4) % NEAR], p, __ATOMIC_RELEASE);
	__atomic_store_n(&g_plan_lock, 0u, __ATOMIC_RELEASE);
	return p;
}

/* ---- the sprite ---- */
/* the turned square: two triangles at `place` (x y z, w its size) turned by `angle`, facing the camera, seen through the
 * view at `view` (4 rows; then its culling numbers). Writes six vertices of nine floats at `to` (place, colour, picture)
 * unless outside of the view. s17, s18: what the camera's tilt makes of its width and height */
static inline bool quad(uint32_t view, uint32_t to, uint32_t pictures, V4 colour, V4 place, V4 angle, V4 wide, V4 high)
{
	const V4 x = SPLAT(place, 0), y = SPLAT(place, 1), z = SPLAT(place, 2), size = SPLAT(place, 3);
	const V4 p = MUL(ld(view + 0x20u), z) + (MUL(ld(view + 0x10u), y) + (MUL(ld(view), x) + ld(view + 0x30u)));
	const V4 r = MUL(size, ALL(0x1.6a09e6p+0f)); /* (0x3fb504f3) */
	const V4 r4 = ld(view + 0x40u), r5 = ld(view + 0x50u), r6 = ld(view + 0x60u);
	const V4 turn = (V4)(I4){0, INT32_MIN, 0, INT32_MIN};
	const V4 pz = SPLAT(p, 2);
	const V4 side = MUL(SHUF(p, p, 0, 0, 1, 1), (V4)((I4)SHUF(r5, r4, 0, 0, 5, 5) ^ (I4)turn)) - r;
	if (!ALL_GT(MUL(pz, SHUF(r5, r4, 2, 2, 6, 6)), side) || !ALL_GT(SPLAT(r6, 0), pz - r) || !ALL_GT(pz + r, SPLAT(r6, 1)))
		return false;
	/* sine and cosine */
	const V4 n = FLOOR(MADD(angle, ALL(0x1.45f306p-1f), ALL(0.5f)));
	const I4 q = TOINT(n);
	V4 a = NMSUB(n, ALL(1.5703125f), angle);
	a = NMSUB(n, ALL(4.837512969970703125e-4f), a);
	a = NMSUB(n, ALL(7.549789954891882e-8f), a);
	const V4 aa = MUL(a, a);
	const V4 s = MADD(MUL(MADD(MADD(aa, ALL(-1.9515295891e-4f), ALL(8.3321608736e-3f)), aa, ALL(-1.6666654611e-1f)), aa), a, a);
	const V4 c = MADD(MUL(aa, aa), MADD(MADD(aa, ALL(2.443315711809948e-5f), ALL(-1.388731625493765e-3f)), aa,
		ALL(4.166664568298827e-2f)), NMSUB(aa, ALL(0.5f), ALL(1.0f)));
	const I4 one = {1, 1, 1, 1}, two = {2, 2, 2, 2}, top = {INT32_MIN, INT32_MIN, INT32_MIN, INT32_MIN};
	const I4 odd = (I4)((q & one) == one);
	const V4 sn = (V4)((I4)PICK(s, c, odd) ^ ((I4)((q & two) == two) & top));
	const V4 cs = (V4)((I4)PICK(c, s, odd) ^ ((I4)(((q + one) & two) == two) & top));
	/* the corners */
	const V4 k = MUL(size, SPLAT(p, 3));
	const V4 u = MUL(k, MUL(cs, wide) - MUL(sn, high)), v = MUL(k, MUL(cs, high) + MUL(sn, wide));
	const V4 xy = SHUF(p, p, 0, 1, 0, 1);
	const V4 p01 = xy + (V4)((I4)SHUF(u, v, 0, 4, 4, 0) ^ (I4){INT32_MIN, INT32_MIN, 0, INT32_MIN}); /* (-u -v, v -u) */
	const V4 p25 = xy + (V4)((I4)SHUF(v, u, 0, 4, 4, 0) ^ (I4){INT32_MIN, 0, 0, 0}); /* (-v u, u v) */
	const V4 zr = SHUF(p, colour, 2, 4, 5, 6); /* z r g b */
	const V4 uv = ld(pictures); /* (left, right, bottom, top: 8 c 10 14) */
	const V4 ba = SHUF(colour, uv, 2, 3, 4, 5), rt = SHUF(uv, uv, 1, 3, 1, 2); /* b a left right; right top right bottom */
	const V4 w0 = SHUF(p01, zr, 0, 1, 4, 5), w1 = SHUF(colour, uv, 1, 2, 3, 4); /* x0 y0 z r; g b a left */
	const V4 w2 = SHUF(SHUF(uv, p01, 3, 6, 7, 3), zr, 0, 1, 2, 4); /* top x1 y1 z */
	const V4 w4 = SHUF(rt, p25, 0, 1, 4, 5); /* right top x2 y2 */
	const V4 w6 = SHUF(SHUF(colour, uv, 3, 4, 6, 3), p01, 0, 1, 2, 6); /* a left bottom x1 */
	const V4 w7 = SHUF(p01, zr, 3, 4, 5, 6), w8 = SHUF(ba, uv, 0, 1, 3, 7); /* y1 z r g; b a right top */
	const V4 w9 = SHUF(p25, zr, 0, 1, 4, 5); /* x2 y2 z r */
	const V4 w11 = SHUF(SHUF(uv, p25, 2, 6, 7, 2), zr, 0, 1, 2, 4); /* bottom x5 y5 z */
	const V4 w13 = SHUF(rt, rt, 2, 3, 2, 3); /* right bottom */
#if defined(VMX)
	/* 54 words on from any word: the bytes turned and moved by one permutation, whole lines but for the two ends */
	unsigned char *at = (unsigned char *)G(to);
	__vector unsigned char by = vec_lvsr(0, at);
	by = vec_perm(by, by, k_swap);
	__vector unsigned char line = vec_perm((__vector unsigned char)w0, (__vector unsigned char)w0, by);
	const uint32_t off = ((uint32_t)(uintptr_t)at & 15u) >> 2;
	for (uint32_t i = 0; i < 4u - off; ++i)
		vec_ste((__vector unsigned int)line, (int)(4u * i), (unsigned int *)at);
#define LINE(i, before, now) \
	vec_st(vec_perm((__vector unsigned char)(before), (__vector unsigned char)(now), by), 16 * (i), at)
	LINE(1, w0, w1);
	LINE(2, w1, w2);
	LINE(3, w2, colour);
	LINE(4, colour, w4);
	LINE(5, w4, zr);
	LINE(6, zr, w6);
	LINE(7, w6, w7);
	LINE(8, w7, w8);
	LINE(9, w8, w9);
	LINE(10, w9, w1);
	LINE(11, w1, w11);
	LINE(12, w11, colour);
#undef LINE
	line = vec_perm((__vector unsigned char)colour, (__vector unsigned char)w13, by);
	unsigned int *end = (unsigned int *)(at + 4u * (4u - off) + 16u * 12u); /* (a line's start) */
	for (uint32_t i = 0; i < 2u + off && i < 4u; ++i)
		vec_ste((__vector unsigned int)line, (int)(4u * i), end);
	if (off == 3u)
		vec_ste((__vector unsigned int)vec_perm((__vector unsigned char)w13, (__vector unsigned char)w13, by), 16, end);
#else
	const V4 words[14] = {w0, w1, w2, colour, w4, zr, w6, w7, w8, w9, w1, w11, colour, w13};
	for (uint32_t i = 0; i < 54u; ++i) {
		uint32_t b;
		memcpy(&b, (const uint8_t *)words + 4u * i, 4);
		WR32(to + 4u * i, b);
	}
#endif
	return true;
}

/* ---- the particle ---- */
/* guest code at t, with c's registers but r0 to r3 and sp */
static void call_out(Cpu *c, uint32_t t, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t sp)
{
	uint32_t kept[16];
	memcpy(kept, c->r, sizeof kept);
	(void)gow_call_pointer(c, t, r0, r1, r2, r3, sp);
	memcpy(c->r, kept, sizeof kept);
}

/* ---- God of War's emitter 4, the flat ring (gow1_811183ea), native ----
 * ctx (+0 the count, +8 where the triangles go), view (the camera's matrix, rows at +0, +0x10, +0x20, +0x30, and the view's
 * bounds at +0x44 to +0x64), params (+0x20 and +0x24 the turn's cosine and sine, +0x28 its sides n), own (the particle:
 * +0 and +0x10 the centre's and the rim's colour and picture, +0x20 its place, +0x2c its size). The place in the camera's
 * space (each row by its coordinate, added in the NEON's order); left out when wholly outside the view (gow1_8111a158);
 * else the rim's 2n points, from (-size, 0) turned n times and the same n mirrored, and 2n triangles of 84 bytes (the
 * centre and two neighbours on the rim, 28 bytes a corner) counted as 6n corners. Products rounded before each sum, as the VFP's vmla, vnmls.
 * False: left to the original (a size the original's stack would not hold, memory not whole) */
static inline float fat(uint32_t a)
{
	const uint32_t b = RD32(a);
	float f;
	memcpy(&f, &b, 4);
	return f;
}
static inline void fput(uint32_t a, float f)
{
	uint32_t b;
	memcpy(&b, &f, 4);
	WR32(a, b);
}
static bool ngon(uint32_t ctx, uint32_t view, uint32_t params, uint32_t own)
{
	if (!whole(ctx, 12u) || !whole(view, 0x68u) || !whole(params, 0x2cu) || !whole(own, 0x30u))
		return false;
	const int32_t n = (int32_t)RD32(params + 0x28u);
	if (n < 1 || n > 10) /* (the original's 0x168 bytes of stack hold 20 rim points) */
		return false;
	const float px = fat(own + 0x20u), py = fat(own + 0x24u), pz = fat(own + 0x28u);
	float cx = fat(view + 0x30u), cy = fat(view + 0x34u), cz = fat(view + 0x38u);
	cx = cx + fat(view + 0x00u) * px; cy = cy + fat(view + 0x04u) * px; cz = cz + fat(view + 0x08u) * px;
	cx = cx + fat(view + 0x10u) * py; cy = cy + fat(view + 0x14u) * py; cz = cz + fat(view + 0x18u) * py;
	cx = cx + fat(view + 0x20u) * pz; cy = cy + fat(view + 0x24u) * pz; cz = cz + fat(view + 0x28u) * pz;
	const float size = fat(own + 0x2cu), scale = fat(0x812b7748u), rad = size * scale;
	/* outside the view (each test as the original's: a NaN tests false and stays in) */
	if (cz - rad >= fat(view + 0x60u) || cz + rad <= fat(view + 0x64u))
		return true;
	{
		const float a = cz * fat(view + 0x58u), w = cx * fat(view + 0x50u);
		if (a <= w - rad || a <= -w - rad)
			return true;
		const float b = cz * fat(view + 0x48u), h = cy * fat(view + 0x44u);
		if (b <= h - rad || b <= -h - rad)
			return true;
	}
	const uint32_t buf = RD32(ctx + 8u), tris = 2u * (uint32_t)n;
	if (!whole(buf, 84u * tris))
		return false;
	float ring[20][2];
	const float cs = fat(params + 0x20u), sn = fat(params + 0x24u);
	float x = -(size * scale), y = 0.f;
	for (int32_t i = 0; i < n; ++i) {
		ring[i][0] = x + cx;
		ring[i][1] = y + cy;
		ring[n + i][0] = cx - x;
		ring[n + i][1] = cy - y;
		const float x2 = cs * x - sn * y, y2 = cs * y + sn * x;
		x = x2;
		y = y2;
	}
	WR32(ctx + 8u, buf + 84u * tris);
	uint32_t centre[4], rim[4];
	for (int k = 0; k < 4; ++k) {
		centre[k] = RD32(own + 4u * (uint32_t)k);
		rim[k] = RD32(own + 0x10u + 4u * (uint32_t)k);
	}
	for (uint32_t k = 0; k < tris; ++k) {
		const uint32_t t = buf + 84u * k, a = k, b = k + 1u < tris ? k + 1u : 0u;
		fput(t, cx); fput(t + 4u, cy); fput(t + 8u, cz);
		for (int j = 0; j < 4; ++j)
			WR32(t + 12u + 4u * (uint32_t)j, centre[j]);
		fput(t + 28u, ring[a][0]); fput(t + 32u, ring[a][1]); fput(t + 36u, cz);
		for (int j = 0; j < 4; ++j)
			WR32(t + 40u + 4u * (uint32_t)j, rim[j]);
		fput(t + 56u, ring[b][0]); fput(t + 60u, ring[b][1]); fput(t + 64u, cz);
		for (int j = 0; j < 4; ++j)
			WR32(t + 68u + 4u * (uint32_t)j, rim[j]);
	}
	WR32(ctx, RD32(ctx) + 3u * tris); /* (the corners) */
	return true;
}

/* 0: left to the original, nothing written; 1: done, a turned square or nothing to draw; 2: done, another shape */
static inline int particle(Cpu *c, uint32_t pictures, uint32_t quad_function)
{
	const uint32_t sys = c->r[0], attr = c->r[1], desc = c->r[2], regs = c->r[3], sp = c->r[13], frame = sp - FRAME;
	const uint32_t state = RD32(sp), ctx = RD32(sp + 4u), shape = RD32(desc + 4u), params = RD32(desc + 8u) & ~3u;
	if (!whole(sys, 0xe0u) || !whole(attr, 0x80u) || !whole(desc, 0x90u) || !whole(regs, 16u * (REGS + 8u)) ||
		!whole(frame, FRAME + 16u) || !whole(state, 16u) || (ctx & 3u) || shape >= 14u)
		return 0;
	const Plan *p = __atomic_load_n(&g_near[(desc >> 4) % NEAR], __ATOMIC_RELAXED); /* (its reads wait for the address) */
	if (__builtin_expect(!p || !plan_is(p, desc), 0) && !(p = plan_find(desc)))
		return 0;
	if (!p->usable)
		return 0;

	/* the random state, times 65536 (out of 0 to 1: the original) */
	const V4 c65536 = ALL(65536.f), zero = ALL(0.f);
	V4 x = zero, n = zero;
	if (p->randoms) {
		x = ld(state);
		n = TRUNC(MADD(x, c65536, ALL(0.5f)));
		if (!ALL_LE(n, c65536) || !ALL_LE(zero, n))
			return 0;
	}
	/* the camera's tilt */
	const uint32_t view = sys + 0x24u, sprite = RD32(pictures + 0x60u + 4u * shape);
	const bool square = p->quad && (sprite & ~1u) == quad_function;
	uint32_t to = 0;
	V4 wide = zero, high = zero;
	if (square) {
		to = RD32(ctx + 8u);
		const V4 row = ld(view + 0x10u), tilt = SPLAT(row, 2), d = ALL(1.0f) - MUL(tilt, tilt);
		if (!whole(to, 216u) || !ALL_GT(d, zero))
			return 0;
		V4 e = RSQRTE(d);
		e = MADD(MUL(e, ALL(0.5f)), NMSUB(d, MUL(e, e), ALL(1.0f)), e);
		e = MADD(MUL(e, ALL(0.5f)), NMSUB(d, MUL(e, e), ALL(1.0f)), e);
		wide = MUL(SPLAT(row, 1) + SPLAT(row, 0), e);
		high = MUL(SPLAT(row, 1) - SPLAT(row, 0), e);
	}

	/* from here on the particle is done here */
	uint32_t i = 0;
	for (; i < p->copies; ++i)
		st(regs + 16u * p->to[i], ld(attr + 16u * p->from[i]));
	for (; i < p->copy_w; ++i)
		st_w(regs + 16u * p->to[i], ld(attr + 16u * p->from[i]));
	if (p->randoms) {
		uint32_t range = regs + 16u;
		for (i = 0; i < p->randoms; ++i, range += 32u) {
			const V4 v = ld(range) + MUL(x, ld(range + 16u));
			if (i < p->random_whole)
				st(regs + 16u * p->random[i], v);
			else
				st_w(regs + 16u * p->random[i], v);
			/* (x * 65536 * 75 mod 65537, in whole numbers under 2^24: exact) */
			const V4 m = MUL(n, ALL(75.f));
			n = NMSUB(TRUNC(MUL(m, ALL(1.f / 65537.f))), ALL(65537.f), m);
			x = MUL(n, ALL(1.f / 65536.f));
		}
		st(state, x + zero);
	}
	const V4 r0 = ld(regs), born = SPLAT(r0, 3);
	if (!ALL_LE(zero, born))
		return 1;
	const V4 t0 = ld_host(&c->vfp.f[VFP_SI(0)]) - born, step = SPLAT(ld(sys + 0xccu), 0), t1 = t0 - step;
	const V4 h0 = MUL(MUL(t0, ALL(0.5f)), t0), h1 = MUL(MUL(t1, ALL(0.5f)), t1);

	V4 out[17];
	uint32_t o = 0;
	for (i = 0; i < p->values; ++i) {
		const uint32_t src = regs + 16u * p->source[i];
		const V4 a = ld(src);
		switch (p->kind[i]) {
		case 0:
			out[o++] = a;
			break;
		case 1:
			out[o] = MUL(a - ld(src + 16u), t1);
			out[o + 1u] = a;
			o += 2u;
			break;
		case 2:
		case 3:
			out[o++] = a + MUL(ld(src + 16u), t0);
			break;
		case 4:
		case 5:
			out[o++] = (a + MUL(ld(src + 16u), t0)) + MUL(ld(src + 32u), h0);
			break;
		case 11: {
			const V4 b = ld(src + 16u);
			out[o] = a + MUL(b, t1);
			out[o + 1u] = a + MUL(b, t0);
			o += 2u;
			break;
		}
		case 12: {
			const V4 b = ld(src + 16u), d = ld(src + 32u);
			out[o] = (a + MUL(b, t1)) + MUL(d, h1);
			out[o + 1u] = (a + MUL(b, t0)) + MUL(d, h0);
			o += 2u;
			break;
		}
		case 16:
			out[o++] = MUL(a, ld(src + 16u));
			break;
		case 17:
			out[o++] = MUL(a, ld(src + 16u) + MUL(ld(src + 32u), t0));
			break;
		case 18:
			out[o++] = MUL(a, (ld(src + 16u) + MUL(ld(src + 32u), t0)) + MUL(ld(src + 48u), h0));
			break;
		default: { /* 8 (slowed by the air: an exponential) and 15 (the picture's corners): the game's */
			const union { V4 v[8]; float f[8][4]; } s = {.v = {t0, h0, t1, h1, r0, step}};
			const float time = c->vfp.f[VFP_SI(0)];
			for (uint32_t k = 0; k < 8u; ++k)
				c->vfp.f[VFP_SI(k)] = k < 4u ? s.f[k][0] : k < 7u ? s.f[4][k - 4u] : s.f[5][0];
			call_out(c, RD32(pictures + 0x10u + 4u * p->kind[i]), src, frame + OUT_AT, 0, 0, frame);
			if (c->stop)
				return 1;
			c->vfp.f[VFP_SI(0)] = time;
			if (p->kind[i] == 8u)
				out[o++] = ld(frame + OUT_AT);
			break;
		}
		}
	}
	if (square) {
		V4 colour = out[p->colour], place = out[p->place];
		if (p->colour_w != p->colour)
			colour = SHUF(colour, out[p->colour_w], 0, 1, 2, 7);
		if (p->place_w != p->place)
			place = SHUF(place, out[p->place_w], 0, 1, 2, 7);
		if (quad(view, to, pictures, colour, place, SPLAT(out[p->angle], 3), wide, high)) {
			WR32(ctx + 8u, to + 216u);
			WR32(ctx, RD32(ctx) + 6u);
		}
		return 1;
	}
	const uint32_t own = frame + OWN_AT;
	for (i = 0; i < p->whole; ++i)
		st(own + 16u * p->own[i], out[i]);
	for (; i < p->only_w; ++i)
		st_w(own + 16u * p->own[i], out[i]);
	if (sprite && !(quad_function == 0x81117d78u && (sprite & ~1u) == 0x811183eau && ngon(ctx, view, regs + params, own)))
		call_out(c, sprite, ctx, view, regs + params, own, frame);
	return 2;
}

/* ---- the check against the original ---- */
#if !defined(PARTICLE_CHECKS)
#define PARTICLE_CHECKS 600
#endif
enum { CHECKS = PARTICLE_CHECKS, SEEN = 1024 };
static uint32_t g_off, g_checked[3];
static Cpu *g_original; /* the thread whose call must run the original */

typedef struct {
	uint32_t regs[4 * REGS], state[4], ctx[4], uv[4], drawn[SEEN];
} Seen;
static Seen g_before, g_want; /* (one thread checks at a time) */
static uint32_t g_check_lock;

static float as_float(uint32_t b)
{
	float f;
	memcpy(&f, &b, 4);
	return f;
}
static bool alike(uint32_t a, uint32_t b, bool about)
{
	const float x = as_float(a), y = as_float(b);
	if (a == b || x == y || ((x != x && y != y) && a != 0x7fc0deadu))
		return true;
	return about && fabsf(x - y) <= 2e-3f + 2e-5f * (fabsf(x) + fabsf(y));
}
static void copy_out(Seen *s, const Cpu *c, uint32_t pictures, bool back)
{
	const uint32_t state = RD32(c->r[13]), ctx = RD32(c->r[13] + 4u);
	const struct { uint32_t at, n; uint32_t *w; } part[4] = {{c->r[3], 4 * REGS, s->regs}, {state, 4, s->state},
		{ctx, 4, s->ctx}, {pictures, 4, s->uv}};
	for (uint32_t k = 0; k < 4u; ++k)
		for (uint32_t i = 0; i < part[k].n; ++i) {
			if (back)
				WR32(part[k].at + 4u * i, part[k].w[i]);
			else
				part[k].w[i] = RD32(part[k].at + 4u * i);
		}
}

/* (what is drawn: only as far as the original went; the memory after it is others') */
static __attribute__((noinline)) int check(Cpu *c, uint32_t pictures, uint32_t quad_function, void (*original)(Cpu *c))
{
	const uint32_t from = RD32(RD32(c->r[13] + 4u) + 8u);
	if (__atomic_exchange_n(&g_check_lock, 1u, __ATOMIC_ACQUIRE))
		return 0;
	if (!gow_guest_range_valid(c->r[3], 16u * REGS)) {
		__atomic_store_n(&g_check_lock, 0u, __ATOMIC_RELEASE);
		return 0;
	}
	static Cpu in, after;
	static Seen now;
	in = *c;
	copy_out(&g_before, c, pictures, false);
	g_original = c;
	original(c);
	g_original = 0;
	after = *c;
	*c = in;
	copy_out(&g_want, c, pictures, false);
	uint32_t drawn = (g_want.ctx[2] - from) / 4u;
	if (drawn > SEEN)
		drawn = SEEN;
	for (uint32_t i = 0; i < drawn; ++i) {
		g_want.drawn[i] = RD32(from + 4u * i);
		WR32(from + 4u * i, 0x7fc0dead);
	}
	copy_out(&g_before, c, pictures, true);
	const int did = particle(c, pictures, quad_function);
	uint32_t bad = 0, first = 0, got = 0, want = 0;
	if (did) {
		copy_out(&now, c, pictures, false);
		const uint32_t fixed = (sizeof now - sizeof now.drawn) / 4u, *a = (const uint32_t *)&now,
			*b = (const uint32_t *)&g_want;
		for (uint32_t i = 0; i < drawn; ++i)
			now.drawn[i] = RD32(from + 4u * i);
		for (uint32_t i = 0; i < fixed + drawn; ++i)
			if (!alike(a[i], b[i], i >= fixed) && !bad++)
				first = i, got = a[i], want = b[i];
	}
	copy_out(&g_want, c, pictures, true);
	for (uint32_t i = 0; i < drawn; ++i)
		WR32(from + 4u * i, g_want.drawn[i]);
	*c = after;
	if (bad) {
		g_off = 1;
		xsdk_log_write("gow: particles: %u values differ from the original's (number %u: %08X for %08X, descriptor %08X): "
			"the original from now on", (unsigned)bad, (unsigned)first, (unsigned)got, (unsigned)want, (unsigned)in.r[2]);
	} else if (++g_checked[did] == CHECKS && did) {
		xsdk_log_write("gow: particles: %u %s as the original's: native from now on (%u plans, %u calls left to it)",
			(unsigned)CHECKS, did == 1 ? "sprites" : "particles of the other shapes", (unsigned)g_plan_count,
			(unsigned)g_checked[0]);
	}
	__atomic_store_n(&g_check_lock, 0u, __ATOMIC_RELEASE);
	return 1;
}

/* at the function's start. 1: the particle is done. game: 1 or 2 */
int gow_particle(Cpu *c, int game, void (*original)(Cpu *c))
{
	const uint32_t pictures = game == 1 ? 0x812b7750u : 0x812df808u, quad_function = game == 1 ? 0x81117d78u : 0x8114ddc8u;
	if (g_off || g_original == c)
		return 0;
	if (__builtin_expect(g_checked[1] < CHECKS, 0))
		return check(c, pictures, quad_function, original);
	return particle(c, pictures, quad_function) != 0;
}
