/* MPEG-1 slices decoded fast, for the 1280x720 movies (movie.c): pl_mpeg reads the file, finds the pictures and keeps
 * the frames; the slices of its I and P pictures are decoded here, each on its own, so several threads share a picture
 * (a P picture reads only the one before it). Table-driven codes from a 64-bit bit buffer instead of a tree walked a
 * bit at a time, and VMX for the motion compensation and the inverse DCT. Every VMX kernel has a scalar twin:
 * mf_init compares them once and keeps the scalar ones if any differs. Included after pl_mpeg's implementation. */
#ifndef GOW_MPEG_FAST_H
#define GOW_MPEG_FAST_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#if defined(__ALTIVEC__) && !defined(MF_EMULATED)
#include <altivec.h>
typedef __vector unsigned char mf_u8;
typedef __vector signed short mf_s16;
typedef __vector signed int mf_s32;
typedef __vector unsigned int mf_u32;
typedef __vector float mf_f32;
#define MF_VMX 1
#elif defined(MF_EMULATED)
#define MF_VMX 1
#endif

/* ---- codes ---- */
typedef struct { int8_t value; uint8_t bits; } MfCode;
typedef struct { uint8_t run, bits; int16_t level; } MfCoeff; /* level 0: escape (bits 6), -1: invalid */
static MfCode mf_addr[2048], mf_type[4][64], mf_cbp[512], mf_motion[2048], mf_dc[2][256];
static MfCoeff mf_short[256], mf_long[1024]; /* by the next 8 bits; by the next 16 when the first 6 are 0 */
static float mf_scale[64] __attribute__((aligned(16)));  /* the AAN transform's factors, transposed as the blocks */
static uint8_t mf_zigzag[64];                             /* the place of the nth coefficient, transposed */

static void mf_walk(const plm_vlc_t *t, MfCode *out, int width)
{
	for (int c = 0; c < 1 << width; ++c) {
		int at = 0, n = 0;
		out[c].bits = 0;
		while (n < width) {
			const plm_vlc_t *e = &t[at + ((c >> (width - 1 - n)) & 1)];
			++n;
			if (e->index <= 0) {
				if (e->index == 0) {
					out[c].value = (int8_t)e->value;
					out[c].bits = (uint8_t)n;
				}
				break;
			}
			at = e->index;
		}
	}
}

static MfCoeff mf_walk_coeff(uint32_t bits16)
{
	int at = 0;
	for (int n = 1; n <= 16; ++n) {
		const plm_vlc_uint_t *e = &PLM_VIDEO_DCT_COEFF[at + (int)((bits16 >> (16 - n)) & 1u)];
		if (e->index < 0)
			break;
		if (e->index == 0) {
			if (e->value == 0xFFFFu)
				return (MfCoeff){0, (uint8_t)n, 0};
			return (MfCoeff){(uint8_t)(e->value >> 8), (uint8_t)n, (int16_t)(e->value & 0xFF)};
		}
		at = e->index;
	}
	return (MfCoeff){0, 0, -1};
}

/* ---- bits ---- */
typedef struct {
	uint64_t acc; /* the next bits, from the top */
	int n;        /* how many of them are there */
	const uint8_t *p, *end;
} MfBits;
static inline uint32_t mf_be32(const uint8_t *p)
{
	uint32_t x;
	memcpy(&x, p, 4);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	x = __builtin_bswap32(x);
#endif
	return x;
}
static inline void mf_fill(MfBits *b)
{
	if (b->n <= 32) {
		b->acc |= (uint64_t)(b->p + 4 <= b->end ? mf_be32(b->p) : 0u) << (32 - b->n);
		b->p += 4;
		b->n += 32;
	}
}
static inline uint32_t mf_peek(const MfBits *b, int k) { return (uint32_t)(b->acc >> (64 - k)); }
static inline void mf_skip(MfBits *b, int k) { b->acc <<= k; b->n -= k; }
static inline uint32_t mf_get(MfBits *b, int k)
{
	uint32_t v = mf_peek(b, k);
	mf_skip(b, k);
	return v;
}
static inline int mf_code(MfBits *b, const MfCode *t, int width, bool *bad)
{
	MfCode c = t[mf_peek(b, width)];
	if (!c.bits)
		*bad = true;
	mf_skip(b, c.bits);
	return c.value;
}

/* ---- the kernels, scalar ---- */
static inline uint8_t mf_clamp(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
static void mf_copy_c(uint8_t *d, const uint8_t *s, int stride, int size, int hx, int hy)
{
	for (int y = 0; y < size; ++y, d += stride, s += stride)
		for (int x = 0; x < size; ++x)
			d[x] = hx && hy ? (uint8_t)((s[x] + s[x + 1] + s[x + stride] + s[x + stride + 1] + 2) >> 2)
				: hx ? (uint8_t)((s[x] + s[x + 1] + 1) >> 1) : hy ? (uint8_t)((s[x] + s[x + stride] + 1) >> 1) : s[x];
}
/* one way of the AAN inverse DCT (as libjpeg's jidctflt) over 8 values, step apart */
static inline void mf_idct1(float *v, int k)
{
	float a = v[0] + v[4 * k], b = v[0] - v[4 * k], c = v[2 * k] + v[6 * k], e = (v[2 * k] - v[6 * k]) * 1.414213562f - c;
	float t0 = a + c, t3 = a - c, t1 = b + e, t2 = b - e;
	float z13 = v[5 * k] + v[3 * k], z10 = v[5 * k] - v[3 * k], z11 = v[k] + v[7 * k], z12 = v[k] - v[7 * k];
	float t7 = z11 + z13, z5 = (z10 + z12) * 1.847759065f;
	float t6 = z5 - z10 * 2.613125930f - t7, t5 = (z11 - z13) * 1.414213562f - t6, t4 = z5 - z12 * 1.082392200f - t5;
	v[0] = t0 + t7, v[7 * k] = t0 - t7, v[k] = t1 + t6, v[6 * k] = t1 - t6;
	v[2 * k] = t2 + t5, v[5 * k] = t2 - t5, v[3 * k] = t3 + t4, v[4 * k] = t3 - t4;
}
/* block: the coefficients, transposed; left all zero. add: onto what d holds */
static void mf_idct_c(uint8_t *d, int stride, int32_t *block, bool add)
{
	float f[64];
	for (int i = 0; i < 64; ++i)
		f[i] = (float)block[i] * mf_scale[i];
	for (int i = 0; i < 8; ++i)
		mf_idct1(f + i, 8);
	for (int i = 0; i < 8; ++i)
		mf_idct1(f + i * 8, 1);
	for (int y = 0; y < 8; ++y)
		for (int x = 0; x < 8; ++x)
			d[y * stride + x] = mf_clamp((add ? d[y * stride + x] : 0) + (int)lrintf(f[x * 8 + y]));
	memset(block, 0, 64 * sizeof *block);
}
static void mf_dc_add_c(uint8_t *d, int stride, int v)
{
	for (int y = 0; y < 8; ++y)
		for (int x = 0; x < 8; ++x)
			d[y * stride + x] = mf_clamp(d[y * stride + x] + v);
}

/* ---- the kernels, VMX ---- */
#ifdef MF_VMX
static inline mf_u8 mf_ldu(const uint8_t *p) { return vec_perm(vec_ld(0, p), vec_ld(15, p), vec_lvsl(0, p)); }
/* the first 8 bytes of v to d, 8-aligned */
static inline void mf_st8(uint8_t *d, mf_u8 v)
{
	mf_u32 r = (mf_u32)vec_perm(v, v, vec_lvsr(0, d));
	vec_ste(r, 0, (uint32_t *)(void *)d);
	vec_ste(r, 4, (uint32_t *)(void *)d);
}
static inline mf_u8 mf_avg4(mf_u8 a, mf_u8 b, mf_u8 c, mf_u8 e)
{
	mf_u8 ab = vec_avg(a, b), ce = vec_avg(c, e);
	/* two rounded averages of averages are one too many where both roundings went up */
	mf_u8 over = vec_and(vec_and(vec_xor(ab, ce), vec_or(vec_xor(a, b), vec_xor(c, e))), vec_splat_u8(1));
	return vec_sub(vec_avg(ab, ce), over);
}
static void mf_copy_v(uint8_t *d, const uint8_t *s, int stride, int size, int hx, int hy)
{
	mf_u8 a = mf_ldu(s), b = hx ? mf_ldu(s + 1) : a;
	for (int y = 0; y < size; ++y, d += stride) {
		mf_u8 r;
		if (hy) {
			s += stride;
			mf_u8 c = mf_ldu(s), e = hx ? mf_ldu(s + 1) : c;
			r = hx ? mf_avg4(a, b, c, e) : vec_avg(a, c);
			a = c, b = e;
		} else {
			r = hx ? vec_avg(a, b) : a;
			s += stride;
			if (y + 1 < size) {
				a = mf_ldu(s);
				b = hx ? mf_ldu(s + 1) : a;
			}
		}
		if (size == 16)
			vec_st(r, 0, d);
		else
			mf_st8(d, r);
	}
}
#define MF_K(x) ((mf_f32){x, x, x, x})
static inline void mf_idct4(mf_f32 *v)
{
	const mf_f32 r2 = MF_K(1.414213562f), k1 = MF_K(1.847759065f), k2 = MF_K(2.613125930f), k3 = MF_K(1.082392200f);
	const mf_f32 zero = MF_K(-0.f);
	mf_f32 a = vec_add(v[0], v[4]), b = vec_sub(v[0], v[4]), c = vec_add(v[2], v[6]);
	mf_f32 z13 = vec_add(v[5], v[3]), z10 = vec_sub(v[5], v[3]), z11 = vec_add(v[1], v[7]), z12 = vec_sub(v[1], v[7]);
	mf_f32 e = vec_sub(vec_madd(vec_sub(v[2], v[6]), r2, zero), c);
	mf_f32 t7 = vec_add(z11, z13), z5 = vec_madd(vec_add(z10, z12), k1, zero), q = vec_madd(vec_sub(z11, z13), r2, zero);
	mf_f32 t0 = vec_add(a, c), t3 = vec_sub(a, c), t1 = vec_add(b, e), t2 = vec_sub(b, e);
	mf_f32 t6 = vec_sub(vec_nmsub(z10, k2, z5), t7);
	mf_f32 t5 = vec_sub(q, t6);
	mf_f32 t4 = vec_sub(vec_nmsub(z12, k3, z5), t5);
	v[0] = vec_add(t0, t7), v[7] = vec_sub(t0, t7), v[1] = vec_add(t1, t6), v[6] = vec_sub(t1, t6);
	v[2] = vec_add(t2, t5), v[5] = vec_sub(t2, t5), v[3] = vec_add(t3, t4), v[4] = vec_sub(t3, t4);
}
static inline void mf_transpose4(mf_f32 a, mf_f32 b, mf_f32 c, mf_f32 e, mf_f32 *o)
{
	mf_f32 x = vec_mergeh(a, c), y = vec_mergeh(b, e), z = vec_mergel(a, c), w = vec_mergel(b, e);
	o[0] = vec_mergeh(x, y), o[1] = vec_mergel(x, y), o[2] = vec_mergeh(z, w), o[3] = vec_mergel(z, w);
}
static inline mf_s32 mf_round(mf_f32 v) { return vec_cts(vec_round(v), 0); }
static inline void mf_put_row(uint8_t *d, mf_s16 row, bool add)
{
	if (add) {
		mf_u8 was = vec_ld(0, d);
		was = vec_perm(was, was, vec_lvsl(0, d));
		row = vec_adds(row, (mf_s16)vec_mergeh(vec_splat_u8(0), was));
	}
	mf_st8(d, vec_packsu(row, row));
}
static void mf_idct_v(uint8_t *d, int stride, int32_t *block, bool add)
{
	mf_f32 l[8], h[8], a[8], b[8];
	const mf_f32 zero = MF_K(-0.f);
	const mf_s32 none = vec_splat_s32(0);
	for (int k = 0; k < 8; ++k) {
		l[k] = vec_madd(vec_ctf(vec_ld(0, block + k * 8), 0), vec_ld(0, mf_scale + k * 8), zero);
		h[k] = vec_madd(vec_ctf(vec_ld(16, block + k * 8), 0), vec_ld(16, mf_scale + k * 8), zero);
	}
	for (int k = 0; k < 8; ++k) {
		vec_st(none, 0, block + k * 8);
		vec_st(none, 16, block + k * 8);
	}
	mf_idct4(l);
	mf_idct4(h);
	mf_transpose4(l[0], l[1], l[2], l[3], a);
	mf_transpose4(l[4], l[5], l[6], l[7], b);
	mf_transpose4(h[0], h[1], h[2], h[3], a + 4);
	mf_transpose4(h[4], h[5], h[6], h[7], b + 4);
	mf_idct4(a);
	mf_idct4(b);
	for (int y = 0; y < 8; ++y)
		mf_put_row(d + y * stride, vec_packs(mf_round(a[y]), mf_round(b[y])), add);
}
static void mf_dc_add_v(uint8_t *d, int stride, int v)
{
	int16_t t[8] __attribute__((aligned(16)));
	t[0] = (int16_t)v;
	mf_s16 s = vec_splat(vec_ld(0, t), 0);
	for (int y = 0; y < 8; ++y)
		mf_put_row(d + y * stride, s, true);
}
#endif

static bool mf_vmx; /* the VMX kernels proved right here */
static inline void mf_copy(uint8_t *d, const uint8_t *s, int stride, int size, int hx, int hy)
{
#ifdef MF_VMX
	if (mf_vmx) {
		mf_copy_v(d, s, stride, size, hx, hy);
		return;
	}
#endif
	mf_copy_c(d, s, stride, size, hx, hy);
}
static inline void mf_idct(uint8_t *d, int stride, int32_t *block, bool add)
{
#ifdef MF_VMX
	if (mf_vmx) {
		mf_idct_v(d, stride, block, add);
		return;
	}
#endif
	mf_idct_c(d, stride, block, add);
}
static inline void mf_dc_add(uint8_t *d, int stride, int v)
{
#ifdef MF_VMX
	if (mf_vmx) {
		mf_dc_add_v(d, stride, v);
		return;
	}
#endif
	mf_dc_add_c(d, stride, v);
}
static inline void mf_dc_put(uint8_t *d, int stride, int v)
{
	uint64_t x = mf_clamp(v) * 0x0101010101010101ull;
	for (int y = 0; y < 8; ++y)
		memcpy(d + y * stride, &x, 8);
}

/* the VMX kernels against the scalar ones, on made-up blocks; the number of blocks that differ (an inverse DCT may
 * round one unit apart) */
static int mf_selftest(void)
{
	int bad = 0;
#ifdef MF_VMX
	static uint8_t src[48 * 24] __attribute__((aligned(16))), d0[48 * 24] __attribute__((aligned(16))),
		d1[48 * 24] __attribute__((aligned(16)));
	static int32_t b0[64] __attribute__((aligned(16))), b1[64] __attribute__((aligned(16)));
	uint32_t r = 2463534242u;
#define MF_RND (r ^= r << 13, r ^= r >> 17, r ^= r << 5, r >> 4)
	for (int t = 0; t < 400; ++t) {
		for (unsigned i = 0; i < sizeof src; ++i) {
			src[i] = (uint8_t)(t & 1 ? MF_RND : MF_RND % 3u * 127u + (MF_RND & 1u));
			d0[i] = d1[i] = (uint8_t)MF_RND;
		}
		int size = t & 2 ? 16 : 8, hx = t >> 2 & 1, hy = t >> 3 & 1, off = (int)(MF_RND % 31u), to = size == 8 ? (int)(MF_RND & 1u) * 8 : 0;
		mf_copy_c(d0 + to, src + off, 48, size, hx, hy);
		mf_copy_v(d1 + to, src + off, 48, size, hx, hy);
		bad += memcmp(d0, d1, sizeof d0) != 0;
		memset(b0, 0, sizeof b0);
		for (int k = (int)(MF_RND % 20u); k >= 0; --k) {
			uint32_t at = MF_RND & 63u, v = MF_RND;
			b0[at] = (int32_t)(v % (t & 4 ? 4095u : 201u)) - (t & 4 ? 2047 : 100);
		}
		memcpy(b1, b0, sizeof b0);
		mf_idct_c(d0 + to, 48, b0, t >> 4 & 1);
		mf_idct_v(d1 + to, 48, b1, t >> 4 & 1);
		bool off1 = false;
		for (unsigned i = 0; i < sizeof d0; ++i)
			off1 |= d0[i] > d1[i] + 1 || d1[i] > d0[i] + 1;
		for (int i = 0; i < 64; ++i)
			off1 |= b1[i] != 0;
		bad += off1;
		memcpy(d1, d0, sizeof d0);
		int v = (int)(MF_RND % 511u) - 255;
		mf_dc_add_c(d0 + to, 48, v);
		mf_dc_add_v(d1 + to, 48, v);
		bad += memcmp(d0, d1, sizeof d0) != 0;
	}
#undef MF_RND
#endif
	return bad;
}

/* once, before any picture; the number of self-test blocks that differed (0: VMX in use, where there is any) */
static int mf_init(void)
{
	static bool done;
	static int bad;
	if (done)
		return bad;
	done = true;
	mf_walk(PLM_VIDEO_MACROBLOCK_ADDRESS_INCREMENT, mf_addr, 11);
	mf_walk(PLM_VIDEO_MACROBLOCK_TYPE_INTRA, mf_type[1], 6);
	mf_walk(PLM_VIDEO_MACROBLOCK_TYPE_PREDICTIVE, mf_type[2], 6);
	mf_walk(PLM_VIDEO_CODE_BLOCK_PATTERN, mf_cbp, 9);
	mf_walk(PLM_VIDEO_MOTION, mf_motion, 11);
	mf_walk(PLM_VIDEO_DCT_SIZE_LUMINANCE, mf_dc[0], 8);
	mf_walk(PLM_VIDEO_DCT_SIZE_CHROMINANCE, mf_dc[1], 8);
	for (uint32_t i = 0; i < 256u; ++i)
		mf_short[i] = mf_walk_coeff(i << 8);
	for (uint32_t i = 0; i < 1024u; ++i)
		mf_long[i] = mf_walk_coeff(i);
	for (int i = 0; i < 64; ++i) {
		int u = i >> 3, v = i & 7;
		double su = u ? cos(u * M_PI / 16) * M_SQRT2 : 1, sv = v ? cos(v * M_PI / 16) * M_SQRT2 : 1;
		mf_scale[i] = (float)(su * sv / 8);
		mf_zigzag[i] = (uint8_t)((PLM_VIDEO_ZIG_ZAG[i] & 7) << 3 | PLM_VIDEO_ZIG_ZAG[i] >> 3);
	}
	bad = mf_selftest();
#ifdef MF_VMX
	mf_vmx = bad == 0;
#endif
	return bad;
}

/* ---- a slice ---- */
typedef struct {
	const plm_video_t *v;
	MfBits b;
	int qs, dc[3], mh, mv; /* the motion vector, half pixels (or pixels, full_px) */
	int32_t block[64] __attribute__((aligned(16)));
} MfSlice;

static void mf_predict(MfSlice *s, int col, int row)
{
	const plm_video_t *v = s->v;
	int h = s->mh, w = s->mv;
	if (v->motion_forward.full_px)
		h *= 2, w *= 2;
	const plm_frame_t *f = &v->frame_forward, *d = &v->frame_current;
	for (int p = 0; p < 3; ++p) {
		int size = p ? 8 : 16, stride = p ? v->chroma_width : v->luma_width, high = p ? v->chroma_height : v->luma_height;
		int mx = p ? h / 2 : h, my = p ? w / 2 : w;
		int x = col * size + (mx >> 1), y = row * size + (my >> 1);
		const plm_plane_t *a = p == 0 ? &f->y : p == 1 ? &f->cr : &f->cb, *o = p == 0 ? &d->y : p == 1 ? &d->cr : &d->cb;
		if (x < 0 || y < 0 || x + size + (mx & 1) > stride || y + size + (my & 1) > high)
			continue; /* a broken stream */
		const uint8_t *from = a->data + y * stride + x;
		__builtin_prefetch(from + 8 * stride);
		mf_copy(o->data + row * size * stride + col * size, from, stride, size, mx & 1, my & 1);
	}
}

static int mf_vector(MfSlice *s, int was, bool *bad)
{
	int r_size = s->v->motion_forward.r_size;
	mf_fill(&s->b);
	int c = mf_code(&s->b, mf_motion, 11, bad), d = c;
	if (c && r_size) {
		int r = (int)mf_get(&s->b, r_size);
		d = (((c < 0 ? -c : c) - 1) << r_size) + r + 1;
		d = c < 0 ? -d : d;
	}
	was += d;
	int lim = 16 << r_size;
	return was > lim - 1 ? was - 2 * lim : was < -lim ? was + 2 * lim : was;
}

/* a block's coefficients, and the block onto the picture; false: a broken stream */
static bool mf_block(MfSlice *s, int k, bool intra, int col, int row)
{
	const plm_video_t *v = s->v;
	MfBits b = s->b;
	const uint8_t *qm = intra ? v->intra_quant_matrix : v->non_intra_quant_matrix;
	int n = 0, qs = s->qs, inter = intra ? 0 : 1;
	int32_t *block = s->block;
	mf_fill(&b);
	if (intra) {
		int p = k > 3 ? k - 3 : 0;
		bool bad = false;
		int size = mf_code(&b, mf_dc[p ? 1 : 0], 8, &bad);
		if (bad)
			return false;
		if (size) {
			int x = (int)mf_get(&b, size);
			s->dc[p] += x >> (size - 1) ? x : x - (1 << size) + 1;
		}
		block[0] = s->dc[p] * 8;
		n = 1;
	}
	for (;;) {
		mf_fill(&b);
		int run, level, neg;
		uint32_t w = mf_peek(&b, 16);
		if (w & 0x8000u) {
			if (n && !(w & 0x4000u)) {
				mf_skip(&b, 2);
				break;
			}
			/* 1: run 0, level 1, at the first coefficient; 11 at the others */
			int c = n ? 2 : 1;
			run = 0, level = 1;
			neg = (int)(w >> (15 - c)) & 1;
			mf_skip(&b, c + 1);
		} else {
			MfCoeff c = w < 1024u ? mf_long[w] : mf_short[w >> 8];
			if (c.level > 0) {
				run = c.run, level = c.level;
				mf_skip(&b, c.bits);
				neg = (int)mf_get(&b, 1);
			} else if (!c.level) {
				mf_skip(&b, 6);
				run = (int)mf_get(&b, 6);
				level = (int)mf_get(&b, 8);
				if (level == 0)
					level = (int)mf_get(&b, 8);
				else if (level == 128)
					level = (int)mf_get(&b, 8) - 256;
				else if (level > 128)
					level -= 256;
				neg = level < 0;
				level = neg ? -level : level;
			} else
				goto broken;
		}
		n += run;
		if (n > 63 || b.p > b.end + 12)
			goto broken;
		int at = PLM_VIDEO_ZIG_ZAG[n];
		level = ((2 * level + inter) * qs * qm[at]) >> 4;
		level = level ? (level - 1) | 1 : 0;
		level = level > 2047 ? 2047 : level;
		block[mf_zigzag[n]] = neg ? -level : level;
		++n;
	}
	s->b = b;
	{
		int stride = k < 4 ? v->luma_width : v->chroma_width;
		uint8_t *d = k < 4 ? v->frame_current.y.data + (row * 16 + (k >> 1) * 8) * stride + col * 16 + (k & 1) * 8
			: (k == 4 ? v->frame_current.cb.data : v->frame_current.cr.data) + row * 8 * stride + col * 8;
		if (n == 1) {
			int dc = block[0];
			block[0] = 0;
			dc = (dc + 4) >> 3;
			if (intra)
				mf_dc_put(d, stride, dc);
			else if (dc)
				mf_dc_add(d, stride, dc < -255 ? -255 : dc > 255 ? 255 : dc);
		} else
			mf_idct(d, stride, block, !intra);
	}
	return true;
broken:
	memset(block, 0, 64 * sizeof *block);
	return false;
}

/* the slice of macroblock row number (from 1) whose bytes, after its start code, are p..end */
static void mf_slice(const plm_video_t *v, int number, const uint8_t *p, const uint8_t *end)
{
	MfSlice s;
	memset(&s, 0, sizeof s);
	s.v = v;
	s.b.p = p, s.b.end = end;
	/* (whole words from here: the loads stay aligned) */
	while (((uintptr_t)s.b.p & 3u) && s.b.p < end) {
		s.b.acc |= (uint64_t)*s.b.p++ << (56 - s.b.n);
		s.b.n += 8;
	}
	const uint8_t *real = end;
	s.b.end = real + 3; /* (the last word's bytes past the slice are the next start code's, or the buffer's spare ones) */
	int at = (number - 1) * v->mb_width - 1;
	bool first = true, predicted = v->picture_type == PLM_VIDEO_PICTURE_TYPE_PREDICTIVE, bad = false;
	s.dc[0] = s.dc[1] = s.dc[2] = 128;
	mf_fill(&s.b);
	s.qs = (int)mf_get(&s.b, 5);
	while (mf_get(&s.b, 1)) {
		mf_skip(&s.b, 8);
		mf_fill(&s.b);
		if (s.b.p > real + 12)
			return;
	}
	for (;;) {
		int inc = 0, t;
		do {
			mf_fill(&s.b);
			t = mf_code(&s.b, mf_addr, 11, &bad);
			inc += t == 35 ? 33 : 0;
		} while (!bad && t >= 34);
		inc += t;
		if (bad || at + inc >= v->mb_size)
			return;
		if (first)
			at += inc;
		else {
			if (inc > 1) {
				s.dc[0] = s.dc[1] = s.dc[2] = 128;
				s.mh = s.mv = 0;
				for (; inc > 1; --inc) {
					++at;
					if (predicted)
						mf_predict(&s, at % v->mb_width, at / v->mb_width);
				}
			}
			++at;
		}
		first = false;
		int col = at % v->mb_width, row = at / v->mb_width;
		mf_fill(&s.b);
		int type = mf_code(&s.b, mf_type[v->picture_type], 6, &bad);
		if (bad)
			return;
		bool intra = type & 1;
		if (type & 0x10)
			s.qs = (int)mf_get(&s.b, 5);
		if (intra)
			s.mh = s.mv = 0;
		else {
			s.dc[0] = s.dc[1] = s.dc[2] = 128;
			if (type & 8) {
				s.mh = mf_vector(&s, s.mh, &bad);
				s.mv = mf_vector(&s, s.mv, &bad);
			} else
				s.mh = s.mv = 0;
			if (bad)
				return;
			mf_predict(&s, col, row);
		}
		mf_fill(&s.b);
		int cbp = type & 2 ? mf_code(&s.b, mf_cbp, 9, &bad) : intra ? 0x3F : 0;
		if (bad)
			return;
		for (int k = 0; k < 6; ++k)
			if (cbp & 0x20 >> k && !mf_block(&s, k, intra, col, row))
				return;
		if (at >= v->mb_size - 1)
			return;
		mf_fill(&s.b);
		if (!mf_peek(&s.b, 23)) /* the next start code, or the end */
			return;
	}
}

/* the slices of the picture whose first slice start code pl_mpeg has just read: where each begins and ends. The
 * picture is whole in the buffer (plm_video_decode saw the next one's start). Returns how many, and leaves pl_mpeg
 * after them, at the start code that follows */
typedef struct { const uint8_t *p, *end; int number; } MfPiece;
static int mf_pieces(plm_video_t *v, MfPiece *out, int max)
{
	plm_buffer_t *b = v->buffer;
	int n = 0, code = v->start_code;
	while (PLM_START_IS_SLICE(code) && n < max) {
		out[n].number = code & 0xFF;
		out[n].p = b->bytes + (b->bit_index >> 3);
		code = plm_buffer_next_start_code(b);
		out[n].end = b->bytes + (code == -1 ? b->length : (b->bit_index >> 3) - 4u);
		++n;
	}
	v->start_code = code;
	return n;
}
#endif
