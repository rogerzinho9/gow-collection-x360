#include "vita_runtime.h"

#include <pthread.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../memory/guest_memory.h"
#include "xsdk/log.h"
#include "xsdk/thread.h"

/* ---- status line ---- */
static pthread_mutex_t g_status_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_status[160] = "Vita runtime idle";

void gow_vita_status_set(const char *format, ...)
{
	char line[160];
	va_list ap;
	va_start(ap, format);
	vsnprintf(line, sizeof line, format, ap);
	va_end(ap);
	pthread_mutex_lock(&g_status_lock);
	memcpy(g_status, line, sizeof g_status);
	pthread_mutex_unlock(&g_status_lock);
}

void gow_vita_status_get(char *out, unsigned size)
{
	pthread_mutex_lock(&g_status_lock);
	snprintf(out, size, "%s", g_status);
	pthread_mutex_unlock(&g_status_lock);
}

/* ---- modules ---- */
typedef struct {
	const char *name;
	GuestFnQ (*lookup)(uint32_t);
	const char *(*import_name)(uint32_t);
	int (*is_arm)(uint32_t);
} Module;

#define MAX_MODULES 16
static Module g_modules[MAX_MODULES];
static int g_module_count;

void recomp_register_module(const char *name, GuestFnQ (*lookup)(uint32_t), const char *(*import_name)(uint32_t),
	int (*is_arm)(uint32_t))
{
	if (g_module_count < MAX_MODULES)
		g_modules[g_module_count++] = (Module){name, lookup, import_name, is_arm};
}

/* The programs (the menu and the games) all live at 0x81000000; only the selected one answers. */
static const char *g_program = "eboot";
static bool g_program_chosen; /* gow_vita_select_program done: recomp_lookup keeps what it finds from then on */
const char *gow_vita_program(void) { return g_program; }

static bool is_program(const char *name)
{
	return !strcmp(name, "eboot") || !strcmp(name, "gow1") || !strcmp(name, "gow2");
}

static bool module_active(int i)
{
	return g_modules[i].name == g_program || !is_program(g_modules[i].name) || !strcmp(g_modules[i].name, g_program);
}

bool gow_vita_select_program(const char *name)
{
	for (int i = 0; i < g_module_count; ++i)
		if (!strcmp(g_modules[i].name, name)) {
			g_program = g_modules[i].name;
			__atomic_store_n(&g_program_chosen, true, __ATOMIC_RELEASE);
			xsdk_log_write("vita: program %s selected", name);
			return true;
		}
	xsdk_log_write("vita: program %s is not linked into this build", name);
	return false;
}

/* rt.h's lookups, across every linked module (each table holds only its own addresses) */
static GuestFnQ find_in_modules(uint32_t address)
{
	for (int i = 0; i < g_module_count; ++i) {
		if (!module_active(i))
			continue;
		GuestFnQ f = g_modules[i].lookup(address);
		if (f)
			return f;
	}
	return 0;
}

/* the functions found, by address: the games call through pointers all the time, and each call walked the modules
 * (a name compared for each). The program is chosen before the game's first call and never changes (another one is
 * another XEX start), so only what is found once it is chosen is kept. Two places for each address (the second one
 * when the first is another's); an entry is written once and never changed. */
/* (20 December) On the console an entry is the address and the function in one 64-bit word, read in one load: it was a
 * pointer to a block of its own (the address, the function, the program), two loads one after the other, the second
 * from wherever malloc had put the block */
enum { FOUND_SLOTS = 16384 };
#if (defined(__powerpc__) || defined(__PPC__)) && !defined(__powerpc64__)
typedef uint64_t Found; /* address << 32 | the function; 0 free */
static Found g_found[FOUND_SLOTS] __attribute__((aligned(128)));
static inline bool found_hit(Found e, uint32_t address, GuestFnQ *f)
{
	if ((uint32_t)(e >> 32) != address || !(uint32_t)e)
		return false;
	*f = (GuestFnQ)(uintptr_t)(uint32_t)e;
	return true;
}
static inline void found_keep(Found *slot, uint32_t address, GuestFnQ f)
{
	Found none = 0;
	__atomic_compare_exchange_n(slot, &none, (uint64_t)address << 32 | (uint32_t)(uintptr_t)f, false, __ATOMIC_RELAXED,
		__ATOMIC_RELAXED);
}
static inline Found found_load(const Found *slot) { return __atomic_load_n(slot, __ATOMIC_RELAXED); }
#else
typedef struct { uint32_t address; GuestFnQ f; } FoundEntry;
typedef const FoundEntry *Found;
static Found g_found[FOUND_SLOTS];
static inline bool found_hit(Found e, uint32_t address, GuestFnQ *f)
{
	if (!e || e->address != address)
		return false;
	*f = e->f;
	return true;
}
static inline void found_keep(Found *slot, uint32_t address, GuestFnQ f)
{
	FoundEntry *n = malloc(sizeof *n);
	if (!n)
		return;
	*n = (FoundEntry){address, f};
	Found none = 0;
	if (!__atomic_compare_exchange_n(slot, &none, n, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
		free(n); /* (a slot taken by another address stays its: nothing is freed under a reader) */
}
static inline Found found_load(const Found *slot) { return __atomic_load_n(slot, __ATOMIC_ACQUIRE); }
#endif

static __attribute__((noinline)) GuestFnQ find_function(uint32_t address, Found *slot)
{
	GuestFnQ f = find_in_modules(address);
	if (f && __atomic_load_n(&g_program_chosen, __ATOMIC_ACQUIRE)) {
		Found *other = &g_found[(slot - g_found + 1) & (FOUND_SLOTS - 1u)];
		found_keep(found_load(slot) ? other : slot, address, f);
	}
	return f;
}

GuestFnQ recomp_lookup(uint32_t address)
{
	Found *slot = &g_found[(address >> 1) & (FOUND_SLOTS - 1u)];
	GuestFnQ f;
	if (__builtin_expect(found_hit(found_load(slot), address, &f), 1))
		return f;
	if (found_hit(found_load(&g_found[((address >> 1) + 1u) & (FOUND_SLOTS - 1u)]), address, &f))
		return f;
	return find_function(address, slot);
}

uint64_t gow_call_pointer(Cpu *c, uint32_t t, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t sp)
{
	GuestFnQ f = recomp_lookup(t & ~1u);
	if (__builtin_expect(f != 0, 1))
		return f(c, r0, r1, r2, r3, sp);
	c->r[0] = r0;
	c->r[1] = r1;
	c->r[2] = r2;
	c->r[3] = r3;
	c->r[13] = sp;
	if (t < 0x10000u) {
		/* a method that isn't there: the object it was asked of, for the log (the stop follows) */
		char line[300];
		size_t n = 0;
		const uint32_t at[2] = {r0, gow_guest_range_valid(r0, 4u) ? RD32(r0) : 0u};
		for (int k = 0; k < 2; ++k)
			for (uint32_t i = 0; i < 12u && gow_guest_range_valid(at[k], 48u); ++i)
				n += (size_t)snprintf(line + n, sizeof line - n, "%s%08X", i ? " " : k ? " | " : "", (unsigned)RD32(at[k] + 4u * i));
		xsdk_log_write("vita: call to %08X: r0 %08X r1 %08X r2 %08X r3 %08X: %s", (unsigned)t, (unsigned)r0, (unsigned)r1,
			(unsigned)r2, (unsigned)r3, n ? line : "not an address");
	}
	recomp_call_external(c, t);
	return GOW_RET(c->r[0], c->r[1]);
}

const char *recomp_import_name(uint32_t address)
{
	for (int i = 0; i < g_module_count; ++i) {
		if (!module_active(i))
			continue;
		const char *n = g_modules[i].import_name(address);
		if (n)
			return n;
	}
	return 0;
}

int recomp_is_arm(uint32_t address)
{
	for (int i = 0; i < g_module_count; ++i)
		if (module_active(i) && g_modules[i].lookup(address))
			return g_modules[i].is_arm(address);
	return 0;
}

/* ---- GoW II: an object looked up by a missing name ----
 * gow2_811349f6 (r0 = result, r1 = name) upper-cases the name, hashes it and looks the object up; at the top of the
 * first stairs the script interpreter (gow2_81130522, called from gow2_810110bc) gave it no name and the read of guest
 * address 0 crashed the game on the console (same registers in two builds). tools/recomp_hooks.py calls this first:
 * a missing name is answered as "not found" (result flag 1, object 0), a case its callers already handle, and the
 * caller (and its caller, saved on the guest stack) is logged to find why the script had no name. */
int gow_null_name(Cpu *c)
{
	if (c->r[1] != 0)
		return 0;
	static volatile uint32_t n;
	if (__atomic_add_fetch(&n, 1u, __ATOMIC_RELAXED) <= 20u)
		xsdk_log_write("gow: object lookup without a name (from %08X, its caller %08X), taken as not found",
			(unsigned)c->r[14], (unsigned)RD32(c->r[13] + 4u));
	WR32(c->r[0], 1u);
	c->r[0] = 0;
	return 1;
}

/* the script code then compares the missing object's name (0) with strcasecmp (gow2_810110bc: the console log's second
 * crash, read of guest address 0 in libc's fn_820066cc). A null string is taken as "": tools/recomp_hooks.py calls this
 * first in libc's strcasecmp, in both games (on the Vita a null string never reaches it). */
int gow_null_strcasecmp(Cpu *c)
{
	uint32_t a = c->r[0], b = c->r[1];
	if (a != 0 && b != 0)
		return 0;
	static volatile uint32_t n;
	if (__atomic_add_fetch(&n, 1u, __ATOMIC_RELAXED) <= 20u)
		xsdk_log_write("gow: strcasecmp of a null string (from %08X), taken as empty", (unsigned)c->r[14]);
	uint32_t ca = a ? RD8(a) : 0u, cb = b ? RD8(b) : 0u;
	c->r[0] = ca == cb ? 0u : ca ? 1u : 0xFFFFFFFFu;
	return 1;
}

/* the source of those null strings (console log of cfe42f0: after strcasecmp, gow2_81003b36 read guest address 0 too):
 * the script evaluator gow2_81130522, asked for a string (r2 = 3), gave none, and gow2_810110bc uses the result without
 * a test. tools/recomp_hooks.py gives its callers an empty string instead (and the entity's kept string, below): the
 * name of nothing, which the lookups answer as not found. A guest word of 0, made once. */
static uint32_t empty_string(void)
{
	static volatile uint32_t at;
	uint32_t a = __atomic_load_n(&at, __ATOMIC_ACQUIRE);
	if (!a) {
		uint32_t mine = gow_guest_alloc(16u, 16u);
		if (mine)
			WR32(mine, 0u);
		uint32_t expected = 0;
		if (!__atomic_compare_exchange_n(&at, &expected, mine, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			mine = expected; /* (another thread's: this one's 16 bytes stay unused) */
		a = mine;
	}
	return a;
}

uint32_t gow_empty_string(uint32_t from)
{
	static volatile uint32_t n;
	if (__atomic_add_fetch(&n, 1u, __ATOMIC_RELAXED) <= 20u)
		xsdk_log_write("gow: script string without a value (from %08X), taken as empty", (unsigned)from);
	return empty_string();
}

void gow_entity_string(Cpu *c)
{
	uint32_t e = c->r[0];
	if (!e || !gow_guest_range_valid(e + 0xa0u, 8u) || RD32(e + 0xa0u) != 0xFFFFFFFFu || RD32(e + 0xa4u) != 0u)
		return;
	static volatile uint32_t n;
	if (__atomic_add_fetch(&n, 1u, __ATOMIC_RELAXED) <= 20u)
		xsdk_log_write("gow: entity %08X kept no string (from %08X), given an empty one", (unsigned)e, (unsigned)c->r[14]);
	WR32(e + 0xa4u, empty_string());
}

/* ---- the games' 4x4 matrix product, native ----
 * gow1_8110e65c and gow2_8113d2b4 (the same instructions): out (r0) row i = sum over j of a[i][j] (r1) * b row j (r2);
 * the bones' and objects' transforms go through it (tools/recomp_hooks.py calls this in its place). The recompiled
 * NEON went through memory for every lane, which on Xenon waits for each store to be read back. */
#if defined(__ALTIVEC__)
#include <altivec.h>
#endif
void gow_matmul4(Cpu *c)
{
	uint32_t out = c->r[0], a = c->r[1], b = c->r[2];
#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
	if (!((out | a | b) & 15u)) { /* (16-byte aligned: no row crosses a 16 MiB slice) */
		const __vector unsigned char swap = {3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
		const __vector float zero = (__vector float)vec_splat_u32(0);
		/* a's lane k byte-swapped and splatted by one vperm (vec_splat after the swap went through the stack) */
		const __vector unsigned char s0 = {3, 2, 1, 0, 3, 2, 1, 0, 3, 2, 1, 0, 3, 2, 1, 0};
		const __vector unsigned char s1 = {7, 6, 5, 4, 7, 6, 5, 4, 7, 6, 5, 4, 7, 6, 5, 4};
		const __vector unsigned char s2 = {11, 10, 9, 8, 11, 10, 9, 8, 11, 10, 9, 8, 11, 10, 9, 8};
		const __vector unsigned char s3 = {15, 14, 13, 12, 15, 14, 13, 12, 15, 14, 13, 12, 15, 14, 13, 12};
		const unsigned char *pa = (const unsigned char *)G(a), *pb = (const unsigned char *)G(b);
		__vector unsigned char y0 = vec_ld(0, pb), y1 = vec_ld(16, pb), y2 = vec_ld(32, pb), y3 = vec_ld(48, pb);
		__vector float B0 = (__vector float)vec_perm(y0, y0, swap), B1 = (__vector float)vec_perm(y1, y1, swap),
			B2 = (__vector float)vec_perm(y2, y2, swap), B3 = (__vector float)vec_perm(y3, y3, swap);
#define MROW(i) do { \
		__vector unsigned char x = vec_ld(16 * (i), pa); \
		__vector float r = vec_madd(B0, (__vector float)vec_perm(x, x, s0), zero); \
		r = vec_madd(B1, (__vector float)vec_perm(x, x, s1), r); \
		r = vec_madd(B2, (__vector float)vec_perm(x, x, s2), r); \
		r = vec_madd(B3, (__vector float)vec_perm(x, x, s3), r); \
		vec_st(vec_perm((__vector unsigned char)r, (__vector unsigned char)r, swap), 16 * (i), (unsigned char *)G(out)); \
	} while (0)
		MROW(0);
		MROW(1);
		MROW(2);
		MROW(3);
#undef MROW
		return;
	}
#endif
	union { uint32_t u[16]; float f[16]; } A, B, R;
	for (uint32_t i = 0; i < 16u; ++i) {
		A.u[i] = RD32(a + 4u * i);
		B.u[i] = RD32(b + 4u * i);
	}
	for (int i = 0; i < 4; ++i)
		for (int k = 0; k < 4; ++k)
			R.f[4 * i + k] = ((B.f[k] * A.f[4 * i] + B.f[4 + k] * A.f[4 * i + 1]) + B.f[8 + k] * A.f[4 * i + 2]) +
				B.f[12 + k] * A.f[4 * i + 3];
	for (uint32_t i = 0; i < 16u; ++i)
		WR32(out + 4u * i, R.u[i]);
}

/* ---- the triangle strip builder, native ----
 * gow1_810b31ce and gow2_810e2eac (the same instructions), the GoW II console profile's top function (10-17% of the
 * main thread in every scene). Its NEON loop turns four vectors of four ints a vertex into floats: on Xenon each
 * int <-> float conversion crosses between integer and float registers through memory (a load-hit-store stall each,
 * ~30 a vertex). Here the floats' bits are made in integer registers, rounded as the hardware does.
 *
 * r0 object (its +0xcc: the strip's state S), r1 vertex count, r2 source (16 bytes a vertex, read from r2 - 4: the
 * position, x y z at +4 /16; the word at r2 + 12, the next vertex's first, 0x8000 = restart the strip), r3, [sp], [sp+4]:
 * three streams of four ints a vertex (scales 1, 1/128, 1/4096), each null for a default. S: +0 next index, +4 index
 * count, +8 vertex count, +0xc vertex output (48 bytes a vertex), +0x10 index output (three words a triangle). */
static inline uint32_t i2f_bits(uint32_t x, uint32_t shift)
{
	if (!x)
		return 0u;
	uint32_t sign = x & 0x80000000u, a = sign ? 0u - x : x;
	uint32_t e = 31u - (uint32_t)__builtin_clz(a), m;
	if (e <= 23u) {
		m = a << (23u - e);
	} else {
		uint32_t sh = e - 23u, rem = a & ((1u << sh) - 1u), half = 1u << (sh - 1u);
		m = a >> sh;
		if (rem > half || (rem == half && (m & 1u))) {
			if (++m == 1u << 24) {
				m >>= 1;
				++e;
			}
		}
	}
	return sign | (e + 127u - shift) << 23 | (m & 0x7FFFFFu);
}

static uint32_t g_strip_vmx_calls, g_strip_calls;
static void strip_build(Cpu *c)
{
	if (++g_strip_calls == 20000u || g_strip_calls == 200000u)
		xsdk_log_write("gow: strip builder: %u of %u calls through VMX", (unsigned)g_strip_vmx_calls, (unsigned)g_strip_calls);
	static const uint32_t def_a[4] = {0, 128, 0, 0}, def_b[4] = {128, 128, 128, 128}, def_c[4] = {0, 0, 0, 0};
	uint32_t count = c->r[1], src = c->r[2], pa = c->r[3], sp = c->r[13];
	uint32_t pb = RD32(sp), pc = RD32(sp + 4u);
	uint32_t S = RD32(c->r[0] + 0xccu);
	uint32_t idx = RD32(S), nidx = RD32(S + 4u), nvtx = RD32(S + 8u), out = RD32(S + 12u), tri = RD32(S + 16u);
	int32_t i = 0;
#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
	/* VMX: vcfsx converts four ints at once, rounding to nearest even and scaling by 2^-n exactly as i2f_bits;
	 * the output's three vectors put together by vperm, each word byte-swapped in the same vperm */
	/* (the sources at any 4-byte alignment: lvsl's alignment permute and the byte swap in one vperm, as the guest
	 * buffers of some models are only 4-aligned and their strips went the integer way, ~30 conversions a vertex) */
	if (!(out & 15u) && !(((src - 4u) | pa | pb | pc) & 3u)) {
		g_strip_vmx_calls++;
		const __vector unsigned char sw = {3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
		const __vector unsigned char o0 = {7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 19, 18, 17, 16};
		const __vector unsigned char o1 = {7, 6, 5, 4, 11, 10, 9, 8, 19, 18, 17, 16, 23, 22, 21, 20};
		const __vector unsigned char o2 = {11, 10, 9, 8, 15, 14, 13, 12, 19, 18, 17, 16, 23, 22, 21, 20};
		const __vector signed int da = {0, 128, 0, 0}, db = {128, 128, 128, 128}, dc = {0, 0, 0, 0};
		/* each stream's permute: its alignment (fixed, the strides being 16) with the byte swap */
#define SPERM(a) vec_perm(vec_lvsl(0, (const unsigned char *)G(a)), vec_lvsl(0, (const unsigned char *)G(a)), sw)
		const __vector unsigned char p3 = SPERM(src - 4u), pa_ = pa ? SPERM(pa) : sw, pb_ = pb ? SPERM(pb) : sw,
			pc_ = pc ? SPERM(pc) : sw;
#undef SPERM
#define SLD(a, pm) ((__vector signed int)vec_perm(vec_ld(0, (const unsigned char *)G(a)), vec_ld(15, (const unsigned char *)G(a)), pm))
		for (; i < (int32_t)count; ++i) {
			__builtin_prefetch(G(src + 256u));
			if (pa)
				__builtin_prefetch(G(pa + 256u));
			if (pb)
				__builtin_prefetch(G(pb + 256u));
			if (pc)
				__builtin_prefetch(G(pc + 256u));
			__vector float f3 = vec_ctf(SLD(src - 4u, p3), 4), f0 = vec_ctf(pa ? SLD(pa, pa_) : da, 0);
			__vector float f1 = vec_ctf(pb ? SLD(pb, pb_) : db, 7), f2 = vec_ctf(pc ? SLD(pc, pc_) : dc, 12);
			uint32_t flag = RD32(src + 12u);
			vec_st(vec_perm((__vector unsigned char)f3, (__vector unsigned char)f0, o0), 0, (unsigned char *)G(out));
			vec_st(vec_perm((__vector unsigned char)f0, (__vector unsigned char)f1, o1), 0, (unsigned char *)G(out + 16u));
			vec_st(vec_perm((__vector unsigned char)f1, (__vector unsigned char)f2, o2), 0, (unsigned char *)G(out + 32u));
			++nvtx;
			src += 16u;
			pa += pa ? 16u : 0u;
			pb += pb ? 16u : 0u;
			pc += pc ? 16u : 0u;
			out += 48u;
			if (flag != 0x8000u && (int32_t)(idx + 1u) > 2) {
				WR32(tri + 8u, idx);
				WR32(tri, idx - 2u);
				WR32(tri + 4u, idx - 1u);
				tri += 12u;
				nidx += 3u;
			}
			++idx;
		}
#undef SLD
	}
#endif
	for (; i < (int32_t)count; ++i) {
		uint32_t q0[4], q1[4], q2[4], q3[4];
		for (uint32_t k = 0; k < 4u; ++k) {
			q0[k] = pa ? RD32(pa + 4u * k) : def_a[k];
			q1[k] = pb ? RD32(pb + 4u * k) : def_b[k];
			q2[k] = pc ? RD32(pc + 4u * k) : def_c[k];
			q3[k] = RD32(src - 4u + 4u * k);
		}
		uint32_t flag = RD32(src + 12u);
		WR32(out + 0u, i2f_bits(q3[1], 4));
		WR32(out + 4u, i2f_bits(q3[2], 4));
		WR32(out + 8u, i2f_bits(q3[3], 4));
		WR32(out + 12u, i2f_bits(q0[0], 0));
		WR32(out + 16u, i2f_bits(q0[1], 0));
		WR32(out + 20u, i2f_bits(q0[2], 0));
		WR32(out + 24u, i2f_bits(q1[0], 7));
		WR32(out + 28u, i2f_bits(q1[1], 7));
		WR32(out + 32u, i2f_bits(q1[2], 7));
		WR32(out + 36u, i2f_bits(q1[3], 7));
		WR32(out + 40u, i2f_bits(q2[0], 12));
		WR32(out + 44u, i2f_bits(q2[1], 12));
		++nvtx;
		src += 16u;
		pa += pa ? 16u : 0u;
		pb += pb ? 16u : 0u;
		pc += pc ? 16u : 0u;
		out += 48u;
		if (flag != 0x8000u && (int32_t)(idx + 1u) > 2) {
			WR32(tri + 8u, idx);
			WR32(tri, idx - 2u);
			WR32(tri + 4u, idx - 1u);
			tri += 12u;
			nidx += 3u;
		}
		++idx;
	}
	WR32(S, idx);
	WR32(S + 4u, nidx);
	WR32(S + 8u, nvtx);
	WR32(S + 12u, out);
	WR32(S + 16u, tri);
}

/* the first calls run both (this, then the recompiled original over the same input) and compare what they wrote
 * ("gow: strip builder check" in the log); a difference sends every later call to the original */
#define STRIP_CHECKS 300u
static uint32_t g_strip_checks, g_strip_diffs;

/* 0: check this call, 1: native, 2: the recompiled original */
int gow_strip_mode(void)
{
	if (__atomic_load_n(&g_strip_diffs, __ATOMIC_RELAXED))
		return 2;
	return __atomic_load_n(&g_strip_checks, __ATOMIC_RELAXED) < STRIP_CHECKS ? 0 : 1;
}

void gow_strip_build(Cpu *c)
{
	strip_build(c);
}

void gow_strip_verify(Cpu *c, void (*orig)(Cpu *c))
{
	uint32_t S = RD32(c->r[0] + 0xccu), count = c->r[1];
	if ((int32_t)count < 0 || count > 2048u) {
		orig(c);
		return;
	}
	uint32_t s0[5], r[4], s1[5], s2[5];
	for (uint32_t k = 0; k < 5u; ++k)
		s0[k] = RD32(S + 4u * k);
	for (int k = 0; k < 4; ++k)
		r[k] = c->r[k];
	strip_build(c);
	for (uint32_t k = 0; k < 5u; ++k)
		s1[k] = RD32(S + 4u * k);
	uint32_t vbytes = s1[3] - s0[3], ibytes = s1[4] - s0[4];
	uint8_t *mine = malloc((size_t)vbytes + ibytes + 1u);
	if (!mine) {
		__atomic_store_n(&g_strip_checks, STRIP_CHECKS, __ATOMIC_RELAXED);
		return;
	}
	for (uint32_t k = 0; k < vbytes; ++k)
		mine[k] = RD8(s0[3] + k);
	for (uint32_t k = 0; k < ibytes; ++k)
		mine[vbytes + k] = RD8(s0[4] + k);
	for (uint32_t k = 0; k < 5u; ++k)
		WR32(S + 4u * k, s0[k]);
	for (int k = 0; k < 4; ++k)
		c->r[k] = r[k];
	orig(c);
	unsigned bad = 0;
	for (uint32_t k = 0; k < 5u; ++k) {
		s2[k] = RD32(S + 4u * k);
		bad += s2[k] != s1[k];
	}
	for (uint32_t k = 0; k < vbytes; ++k)
		bad += mine[k] != RD8(s0[3] + k);
	for (uint32_t k = 0; k < ibytes; ++k)
		bad += mine[vbytes + k] != RD8(s0[4] + k);
	free(mine);
	uint32_t n = __atomic_add_fetch(&g_strip_checks, 1u, __ATOMIC_RELAXED);
	if (bad) {
		__atomic_add_fetch(&g_strip_diffs, 1u, __ATOMIC_RELAXED);
		xsdk_log_write("gow: strip builder check: %u differences (count %u, S %08X: %08X %08X %08X vs original %08X %08X %08X); "
			"the original from now on", bad, (unsigned)count, (unsigned)S, (unsigned)s1[0], (unsigned)s1[1],
			(unsigned)s1[2], (unsigned)s2[0], (unsigned)s2[1], (unsigned)s2[2]);
	} else if (n == STRIP_CHECKS) {
		xsdk_log_write("gow: strip builder check: %u calls alike: native from now on", STRIP_CHECKS);
	}
}

/* ---- the skeleton's world matrices, native ----
 * gow1_810d69ee and gow2_8110897c (the same instructions; three of the object's fields 4 bytes apart), 3.6% of GoW II's
 * main thread on the console: for each bone, its world matrix = its local matrix times its parent's, rows as vectors
 * (NEON vmul/vmla by lane), then a constraint function for the bones flagged 0x6000, then a "changed" bit. The
 * recompiled NEON crossed between integer and float registers through memory several times a lane; VMX keeps the
 * rows in vector registers. Multiply and add stay apart (NEON's vmla rounds twice): the product as madd with -0.
 *
 * r0 object (+0x50 local matrices; per game: bone flags words, bone descriptors (16 bytes: +0 flags, +4 first bone,
 * +8 parent), bone count, changed bits), r1 world matrices out, r2 the root's matrix (out[0]). */
typedef struct {
	uint32_t flags_at, desc_at, count_at, bits_at, lr;
} BoneLayout;
static const BoneLayout g_bone_layout[3] = {{0, 0, 0, 0, 0}, {0x54, 0x58, 0x5c, 0x64, 0x810d6b3fu},
	{0x58, 0x5c, 0x60, 0x68, 0x81108acdu}};

/* one row r of a world matrix: ((m0 * l0 + m1 * l1) + m2 * l2) + m3 * l3, lane by lane, as the recompiled NEON did */
static void bone_row_scalar(const uint32_t m[16], const uint32_t l[4], uint32_t r[4])
{
	for (int k = 0; k < 4; ++k) {
		float acc = FZF(FZF(B2F(m[k])) * FZF(B2F(l[0])));
		for (int j = 1; j < 4; ++j)
			acc = FZF(FZF(acc) + FZF(FZF(B2F(m[4 * j + k])) * FZF(B2F(l[j]))));
		r[k] = F2B(acc);
	}
}

/* the bone's "changed" bit: set when there are no bone flags words, else when its parent's is set and its own word */
static inline __attribute__((always_inline)) void bone_mark(const BoneLayout *L, uint32_t obj, uint32_t fa, int32_t i, int32_t parent)
{
	uint32_t pw = obj + L->bits_at + 4u * ((uint32_t)parent >> 5);
	if (!fa || ((RD32(pw) & 1u << ((uint32_t)parent & 31u)) && RD32(fa + 4u * (uint32_t)i))) {
		uint32_t w = obj + L->bits_at + 4u * ((uint32_t)i >> 5);
		WR32(w, RD32(w) | 1u << ((uint32_t)i & 31u));
	}
}

/* the constraint, given the rows in the original's stack frame and the flags as its fifth argument; false: stop */
static __attribute__((noinline)) bool bone_constraint(Cpu *c, const BoneLayout *L, uint32_t sp, uint32_t flags, uint32_t r[16],
	void (*constraint)(Cpu *c))
{
	uint32_t frame = sp - 0xbcu;
	for (uint32_t k = 0; k < 16u; ++k)
		WR32(frame + 8u + 4u * k, r[k]);
	WR32(frame, flags);
	c->r[0] = frame + 8u;
	c->r[1] = frame + 0x18u;
	c->r[2] = frame + 0x28u;
	c->r[3] = frame + 0x38u;
	c->r[13] = frame;
	c->r[14] = L->lr;
	constraint(c);
	c->r[13] = sp;
	if (c->stop)
		return false;
	for (uint32_t k = 0; k < 16u; ++k)
		r[k] = RD32(frame + 8u + 4u * k);
	return true;
}

static void bones_run(Cpu *c, int game, void (*constraint)(Cpu *c))
{
	const BoneLayout *L = &g_bone_layout[game];
	uint32_t obj = c->r[0], out = c->r[1], root = c->r[2], sp = c->r[13], frame = sp - 0xbcu;
	uint32_t local = RD32(obj + 0x50u), fa = RD32(obj + L->flags_at), desc = RD32(obj + L->desc_at);
	int32_t first = (int16_t)RD16(desc + 4u), count = RD16(obj + L->count_at);
#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
	if (!((out | local | root) & 15u)) {
		const __vector unsigned char swap = {3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
		const __vector float negz = {-0.f, -0.f, -0.f, -0.f};
#define BLD(a) ((__vector float)vec_perm(vec_ld(0, (const unsigned char *)G(a)), vec_ld(0, (const unsigned char *)G(a)), swap))
#define BST(v, a) vec_st(vec_perm((__vector unsigned char)(v), (__vector unsigned char)(v), swap), 0, (unsigned char *)G(a))
		/* lane k of a little-endian row, byte-swapped and splatted by one vperm (vec_splat after the swap went through
		 * the stack) */
		const __vector unsigned char s0 = {3, 2, 1, 0, 3, 2, 1, 0, 3, 2, 1, 0, 3, 2, 1, 0};
		const __vector unsigned char s1 = {7, 6, 5, 4, 7, 6, 5, 4, 7, 6, 5, 4, 7, 6, 5, 4};
		const __vector unsigned char s2 = {11, 10, 9, 8, 11, 10, 9, 8, 11, 10, 9, 8, 11, 10, 9, 8};
		const __vector unsigned char s3 = {15, 14, 13, 12, 15, 14, 13, 12, 15, 14, 13, 12, 15, 14, 13, 12};
#define BSPL(r, s) ((__vector float)vec_perm(r, r, s))
#define BROW(l) vec_add(vec_add(vec_add(vec_madd(M0, BSPL(l, s0), negz), vec_madd(M1, BSPL(l, s1), negz)), \
	vec_madd(M2, BSPL(l, s2), negz)), vec_madd(M3, BSPL(l, s3), negz))
		__vector float M0 = BLD(root), M1 = BLD(root + 16u), M2 = BLD(root + 32u), M3 = BLD(root + 48u);
		BST(M0, out);
		BST(M1, out + 16u);
		BST(M2, out + 32u);
		BST(M3, out + 48u);
		if (first < 0 || first >= count)
			return;
		__vector float P0, P1, P2, P3;
		{ /* the previous bone's rows, as the original reads its stack (unset at first) */
			union { __vector float v[4]; uint32_t u[16]; } T;
			for (uint32_t k = 0; k < 16u; ++k)
				T.u[k] = RD32(frame + 8u + 4u * k);
			P0 = T.v[0];
			P1 = T.v[1];
			P2 = T.v[2];
			P3 = T.v[3];
		}
		int32_t last_parent = 0;
		for (int32_t i = first; i < count; ++i) {
			uint32_t d = desc + 16u * (uint32_t)i, lrow = local + 64u * (uint32_t)i, wrow = out + 64u * (uint32_t)i;
			int32_t parent = (int16_t)RD16(d + 8u);
			if (parent != last_parent) {
				if (parent == i - 1) {
					M0 = P0;
					M1 = P1;
					M2 = P2;
					M3 = P3;
				} else {
					uint32_t prow = out + 64u * (uint32_t)parent;
					M0 = BLD(prow);
					M1 = BLD(prow + 16u);
					M2 = BLD(prow + 32u);
					M3 = BLD(prow + 48u);
				}
			}
			__vector unsigned char L0 = vec_ld(0, (const unsigned char *)G(lrow)), L1 = vec_ld(16, (const unsigned char *)G(lrow)),
				L2 = vec_ld(32, (const unsigned char *)G(lrow)), L3 = vec_ld(48, (const unsigned char *)G(lrow));
			__vector float R0 = BROW(L0), R1 = BROW(L1), R2 = BROW(L2), R3 = BROW(L3);
			uint32_t flags = RD32(d);
			if (__builtin_expect((flags & 0x6000u) != 0, 0)) {
				union { __vector float v[4]; uint32_t u[16]; } T;
				T.v[0] = R0;
				T.v[1] = R1;
				T.v[2] = R2;
				T.v[3] = R3;
				if (!bone_constraint(c, L, sp, flags, T.u, constraint))
					return;
				R0 = T.v[0];
				R1 = T.v[1];
				R2 = T.v[2];
				R3 = T.v[3];
			}
			BST(R0, wrow);
			BST(R1, wrow + 16u);
			BST(R2, wrow + 32u);
			BST(R3, wrow + 48u);
			P0 = R0;
			P1 = R1;
			P2 = R2;
			P3 = R3;
			bone_mark(L, obj, fa, i, parent);
			last_parent = parent;
		}
#undef BLD
#undef BST
#undef BROW
#undef BSPL
		return;
	}
#endif
	uint32_t m[16], p[16];
	for (uint32_t k = 0; k < 16u; ++k) {
		m[k] = RD32(root + 4u * k);
		WR32(out + 4u * k, m[k]);
	}
	if (first < 0 || first >= count)
		return;
	for (uint32_t k = 0; k < 16u; ++k)
		p[k] = RD32(frame + 8u + 4u * k);
	int32_t last_parent = 0;
	for (int32_t i = first; i < count; ++i) {
		uint32_t d = desc + 16u * (uint32_t)i, lrow = local + 64u * (uint32_t)i, wrow = out + 64u * (uint32_t)i;
		int32_t parent = (int16_t)RD16(d + 8u);
		if (parent != last_parent) {
			if (parent == i - 1)
				memcpy(m, p, sizeof m);
			else
				for (uint32_t k = 0; k < 16u; ++k)
					m[k] = RD32(out + 64u * (uint32_t)parent + 4u * k);
		}
		uint32_t r[16];
		for (uint32_t j = 0; j < 4u; ++j) {
			uint32_t l[4];
			for (uint32_t k = 0; k < 4u; ++k)
				l[k] = RD32(lrow + 16u * j + 4u * k);
			bone_row_scalar(m, l, r + 4u * j);
		}
		uint32_t flags = RD32(d);
		if ((flags & 0x6000u) && !bone_constraint(c, L, sp, flags, r, constraint))
			return;
		memcpy(p, r, sizeof p);
		for (uint32_t k = 0; k < 16u; ++k)
			WR32(wrow + 4u * k, r[k]);
		bone_mark(L, obj, fa, i, parent);
		last_parent = parent;
	}
}

#define BONE_CHECKS 300u
static uint32_t g_bone_checks, g_bone_diffs;

int gow_bones_mode(void)
{
	if (__atomic_load_n(&g_bone_diffs, __ATOMIC_RELAXED))
		return 2;
	return __atomic_load_n(&g_bone_checks, __ATOMIC_RELAXED) < BONE_CHECKS ? 0 : 1;
}

void gow_bones(Cpu *c, int game, void (*constraint)(Cpu *c))
{
	bones_run(c, game, constraint);
}

/* both, over the same input: the world matrices and the changed bits they wrote (the constraint only rewrites the rows
 * it is given, so running it twice changes nothing) */
void gow_bones_verify(Cpu *c, int game, void (*orig)(Cpu *c), void (*constraint)(Cpu *c))
{
	const BoneLayout *L = &g_bone_layout[game];
	uint32_t obj = c->r[0], out = c->r[1];
	uint32_t count = RD16(obj + L->count_at), bits = obj + L->bits_at, nbits = (count + 31u) / 32u;
	uint32_t wbytes = 64u * (count ? count : 1u);
	uint32_t *keep = malloc(2u * (wbytes + 4u * nbits) + 64u);
	if (!keep) {
		orig(c);
		return;
	}
	uint8_t *before = (uint8_t *)keep, *mine = before + wbytes + 4u * nbits;
	for (uint32_t k = 0; k < wbytes; ++k)
		before[k] = RD8(out + k);
	for (uint32_t k = 0; k < 4u * nbits; ++k)
		before[wbytes + k] = RD8(bits + k);
	uint32_t r[16];
	for (int k = 0; k < 16; ++k)
		r[k] = c->r[k];
	bones_run(c, game, constraint);
	for (uint32_t k = 0; k < wbytes; ++k)
		mine[k] = RD8(out + k);
	for (uint32_t k = 0; k < 4u * nbits; ++k)
		mine[wbytes + k] = RD8(bits + k);
	for (uint32_t k = 0; k < wbytes; ++k)
		WR8(out + k, before[k]);
	for (uint32_t k = 0; k < 4u * nbits; ++k)
		WR8(bits + k, before[wbytes + k]);
	for (int k = 0; k < 16; ++k)
		c->r[k] = r[k];
	orig(c);
	unsigned bad = 0, first_bad = 0xFFFFFFFFu;
	for (uint32_t k = 0; k < wbytes + 4u * nbits; ++k) {
		uint8_t now = k < wbytes ? RD8(out + k) : RD8(bits + k - wbytes);
		if (now != mine[k]) {
			if (!bad)
				first_bad = k;
			++bad;
		}
	}
	free(keep);
	uint32_t n = __atomic_add_fetch(&g_bone_checks, 1u, __ATOMIC_RELAXED);
	if (bad) {
		__atomic_add_fetch(&g_bone_diffs, 1u, __ATOMIC_RELAXED);
		xsdk_log_write("gow: bone matrices check: %u bytes differ (first at +%u of %u, %u bones); the original from now on",
			bad, first_bad, (unsigned)(wbytes + 4u * nbits), (unsigned)count);
	} else if (n == BONE_CHECKS) {
		xsdk_log_write("gow: bone matrices check: %u calls alike: native from now on", BONE_CHECKS);
	}
}

/* ---- the float triangle strip builder, native ----
 * gow1_810b354e and gow2_810e329c (the same instructions): the strip builder's float twin, 3-5% of the main thread in
 * fights. Each vertex (16 bytes; its fourth word the strip flag: 0x8000 restart, 1 the triangle's first two corners
 * swapped) becomes bias + scale * vertex (NEON vmla: product rounded, then the sum), the two constants in the code's
 * literal pool. r0 object (+0xcc the strip state, as strip_build's), r1 vertex count, r2 source. */
static const uint32_t g_strip2_consts[3] = {0, 0x810b35ecu, 0x810e3338u};

/* false: not done here (no VMX, or not 16-byte aligned): the original runs */
static bool strip2_build(Cpu *c, int game)
{
#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
	uint32_t count = c->r[1], src = c->r[2], S = RD32(c->r[0] + 0xccu), k = g_strip2_consts[game];
	uint32_t idx = RD32(S), nidx = RD32(S + 4u), nvtx = RD32(S + 8u), out = RD32(S + 12u), tri = RD32(S + 16u);
	if ((out & 15u) || (src & 3u))
		return false;
	const __vector unsigned char sw = {3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
	/* (a source only 4-aligned too: its alignment permute and the byte swap in one vperm) */
	const __vector unsigned char sp = vec_perm(vec_lvsl(0, (const unsigned char *)G(src)),
		vec_lvsl(0, (const unsigned char *)G(src)), sw);
	const __vector float negz = {-0.f, -0.f, -0.f, -0.f};
#define S2LD(a) ((__vector float)vec_perm(vec_ld(0, (const unsigned char *)G(a)), vec_ld(15, (const unsigned char *)G(a)), sp))
	/* (the literal pool is 4-byte aligned only: its words one by one) */
	union { __vector float v; uint32_t u[4]; } K0, K1;
	for (uint32_t j = 0; j < 4u; ++j) {
		K0.u[j] = RD32(k + 4u * j);
		K1.u[j] = RD32(k + 16u + 4u * j);
	}
	__vector float scale = K0.v, bias = K1.v;
	for (int32_t i = 0; i < (int32_t)count; ++i) {
		__builtin_prefetch(G(src + 256u));
		__vector float v = vec_add(bias, vec_madd(scale, S2LD(src), negz));
		uint32_t flag = RD32(src + 12u);
		vec_st(vec_perm((__vector unsigned char)v, (__vector unsigned char)v, sw), 0, (unsigned char *)G(out));
		out += 16u;
		src += 16u;
		++nvtx;
		uint32_t at = idx++;
		if (flag != 0x8000u && (int32_t)idx > 2) {
			WR32(tri, flag == 1u ? at - 1u : at - 2u);
			WR32(tri + 4u, flag == 1u ? at - 2u : at - 1u);
			WR32(tri + 8u, at);
			tri += 12u;
			nidx += 3u;
		}
	}
#undef S2LD
	WR32(S, idx);
	WR32(S + 4u, nidx);
	WR32(S + 8u, nvtx);
	WR32(S + 12u, out);
	WR32(S + 16u, tri);
	return true;
#else
	(void)c;
	(void)game;
	return false;
#endif
}

#define STRIP2_CHECKS 300u
static uint32_t g_strip2_checks, g_strip2_diffs;

int gow_strip2_mode(void)
{
	if (__atomic_load_n(&g_strip2_diffs, __ATOMIC_RELAXED))
		return 2;
	return __atomic_load_n(&g_strip2_checks, __ATOMIC_RELAXED) < STRIP2_CHECKS ? 0 : 1;
}

int gow_strip2(Cpu *c, int game)
{
	return strip2_build(c, game);
}

/* both over the same input: the vertices, the triangles and the state they wrote */
void gow_strip2_verify(Cpu *c, int game, void (*orig)(Cpu *c))
{
	uint32_t S = RD32(c->r[0] + 0xccu), count = c->r[1];
	if ((int32_t)count <= 0 || count > 65536u) {
		orig(c);
		return;
	}
	uint32_t out = RD32(S + 12u), tri = RD32(S + 16u), nv = 16u * count, nt = 12u * count, all = nv + nt + 20u;
	uint8_t *before = malloc(2u * all), *mine = before ? before + all : 0;
	if (!before) {
		orig(c);
		return;
	}
#define S2AT(j) ((j) < nv ? out + (j) : (j) < nv + nt ? tri + (j) - nv : S + (j) - nv - nt)
	for (uint32_t j = 0; j < all; ++j)
		before[j] = RD8(S2AT(j));
	uint32_t r[16];
	for (int j = 0; j < 16; ++j)
		r[j] = c->r[j];
	bool done = strip2_build(c, game);
	if (done) {
		for (uint32_t j = 0; j < all; ++j)
			mine[j] = RD8(S2AT(j));
		for (uint32_t j = 0; j < all; ++j)
			WR8(S2AT(j), before[j]);
		for (int j = 0; j < 16; ++j)
			c->r[j] = r[j];
	}
	orig(c);
	unsigned bad = 0, first_bad = 0;
	if (done)
		for (uint32_t j = 0; j < all; ++j)
			if (RD8(S2AT(j)) != mine[j] && !bad++)
				first_bad = j;
#undef S2AT
	free(before);
	if (!done)
		return;
	uint32_t n = __atomic_add_fetch(&g_strip2_checks, 1u, __ATOMIC_RELAXED);
	if (bad) {
		__atomic_add_fetch(&g_strip2_diffs, 1u, __ATOMIC_RELAXED);
		xsdk_log_write("gow: float strip check: %u bytes differ (first at +%u of %u, %u vertices); the original from now on",
			bad, first_bad, (unsigned)all, (unsigned)count);
	} else if (n == STRIP2_CHECKS) {
		xsdk_log_write("gow: float strip check: %u calls alike: native from now on", STRIP2_CHECKS);
	}
}

/* ---- the skinned skeleton's matrices, native ----
 * gow2_811095a8, gow1_810d761a and gow1_810d80e2 (the same instructions; GoW I's fields 4 bytes lower, 810d80e2 without
 * the per-bone enable words): the console's busiest game code on the main thread (GoW I 6.4%, GoW II 5%). For each bone
 * from the first one: if its parent changed this frame, it is enabled and within the distance its level of detail asks,
 * its world matrix = local times the parent's (as gow_bones, with the same constraint for bones flagged 0x6000), its
 * changed bit set; and for the bones in the skin's bit mask, skin matrix = the next inverse bind matrix times the world
 * one (the rest get the world matrix). The recompiled NEON crossed between integer and float registers through memory
 * several times a lane; VMX keeps the rows in vector registers.
 *
 * r0 object (+0x50 local matrices; per game: skin header (+0xc its bind matrices, after a 256-bit mask; +0x10 how
 * many), enable words, bone descriptors (16 bytes: +0 flags, +4 first bone, +8 parent, +0xc distance), bone count,
 * changed bits), r1 world matrices out, r2 skin matrices out, r3 the root's matrix, s0 the distance. */
typedef struct {
	uint32_t head_at, enable_at, desc_at, count_at, bits_at, frame, lr, skin;
} SkinLayout;
static const SkinLayout g_skin_layout[6] = {
	{0x64, 0x58, 0x5c, 0x60, 0x68, 100u + 0x1d4u, 0x81109d79u, 1}, /* gow2_811095a8 */
	{0x60, 0x54, 0x58, 0x5c, 0x64, 100u + 0x1d4u, 0x810d7debu, 1}, /* gow1_810d761a */
	{0x60, 0, 0x58, 0x5c, 0x64, 100u + 0x1ccu, 0x810d88a1u, 1},    /* gow1_810d80e2 */
	/* the same walk for world matrices only (no skin: r1 world matrices out, r2 the root's matrix) */
	{0, 0, 0x5c, 0x60, 0x68, 100u + 0xf4u, 0x811094d1u, 0},        /* gow2_811090a0 */
	{0, 0, 0x58, 0x5c, 0x64, 100u + 0xf4u, 0x810d7543u, 0},        /* gow1_810d7112 */
	{0x64, 0, 0x5c, 0x60, 0x68, 100u + 0x1ccu, 0x8110a82fu, 1},    /* gow2_8110a070 (as gow1_810d80e2) */
};

/* the constraint, as the original calls it from its frame (rows at +8, the flags as its fifth argument); false: stop */
static __attribute__((noinline)) bool skin_constraint(Cpu *c, uint32_t frame, uint32_t lr, uint32_t sp, uint32_t flags,
	uint32_t r[16], void (*constraint)(Cpu *c))
{
	for (uint32_t k = 0; k < 16u; ++k)
		WR32(frame + 8u + 4u * k, r[k]);
	WR32(frame, flags);
	c->r[0] = frame + 8u;
	c->r[1] = frame + 0x18u;
	c->r[2] = frame + 0x28u;
	c->r[3] = frame + 0x38u;
	c->r[13] = frame;
	c->r[14] = lr;
	constraint(c);
	c->r[13] = sp;
	if (c->stop)
		return false;
	for (uint32_t k = 0; k < 16u; ++k)
		r[k] = RD32(frame + 8u + 4u * k);
	return true;
}

/* false: not done (rows not 16-byte aligned, or no VMX): the original runs */
static bool skin_run(Cpu *c, int v, void (*constraint)(Cpu *c))
{
#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
	const SkinLayout *L = &g_skin_layout[v];
	uint32_t obj = c->r[0], out0 = c->r[1], out1 = L->skin ? c->r[2] : 0, root = L->skin ? c->r[3] : c->r[2], sp = c->r[13];
	float reach = c->vfp.f[VFP_SI(0)];
	uint32_t head = L->skin ? RD32(obj + L->head_at) : 0, bind = L->skin ? head + RD32(head + 0xcu) : 0;
	uint32_t nbind = L->skin ? RD32(head + 0x10u) : 0;
	uint32_t local = RD32(obj + 0x50u), desc = RD32(obj + L->desc_at), bits = obj + L->bits_at;
	uint32_t enable = L->enable_at ? RD32(obj + L->enable_at) : 0;
	if ((out0 | out1 | root | local | bind) & 15u)
		return false;
	const __vector unsigned char swap = {3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
	const __vector float negz = {-0.f, -0.f, -0.f, -0.f};
	const __vector unsigned char s0 = {3, 2, 1, 0, 3, 2, 1, 0, 3, 2, 1, 0, 3, 2, 1, 0};
	const __vector unsigned char s1 = {7, 6, 5, 4, 7, 6, 5, 4, 7, 6, 5, 4, 7, 6, 5, 4};
	const __vector unsigned char s2 = {11, 10, 9, 8, 11, 10, 9, 8, 11, 10, 9, 8, 11, 10, 9, 8};
	const __vector unsigned char s3 = {15, 14, 13, 12, 15, 14, 13, 12, 15, 14, 13, 12, 15, 14, 13, 12};
#define SLD(a) ((__vector float)vec_perm(vec_ld(0, (const unsigned char *)G(a)), vec_ld(0, (const unsigned char *)G(a)), swap))
#define SST(v, a) vec_st(vec_perm((__vector unsigned char)(v), (__vector unsigned char)(v), swap), 0, (unsigned char *)G(a))
#define SSPL(r, s) ((__vector float)vec_perm(r, r, s))
	/* row a (guest address) of a matrix times M: ((M0 * l0 + M1 * l1) + M2 * l2) + M3 * l3, as NEON's vmul/vmla */
#define SROW(M0, M1, M2, M3, a) ({ __vector unsigned char l_ = vec_ld(0, (const unsigned char *)G(a)); \
	vec_add(vec_add(vec_add(vec_madd(M0, SSPL(l_, s0), negz), vec_madd(M1, SSPL(l_, s1), negz)), \
		vec_madd(M2, SSPL(l_, s2), negz)), vec_madd(M3, SSPL(l_, s3), negz)); })
	/* the skin's bit mask, 32 bits a word just before its matrices: the next bone in it */
	uint32_t mask = bind - 0x20u, w = 0, rest = L->skin ? RD32(mask) : 0, sel = 0xFFFFFFFFu;
#define SNEXT() do { while (!rest) rest = RD32(mask + 4u * ++w); uint32_t lo_ = rest & (0u - rest); rest ^= lo_; \
	sel = 32u * w + (uint32_t)__builtin_ctz(lo_); } while (0)
	if (L->skin)
		SNEXT();
	__vector float M0 = SLD(root), M1 = SLD(root + 16u), M2 = SLD(root + 32u), M3 = SLD(root + 48u);
	SST(M0, out0);
	SST(M1, out0 + 16u);
	SST(M2, out0 + 32u);
	SST(M3, out0 + 48u);
	uint32_t k = 0;
	if (!L->skin) {
	} else if (sel == 0) {
		SST(SROW(M0, M1, M2, M3, bind), out1);
		SST(SROW(M0, M1, M2, M3, bind + 16u), out1 + 16u);
		SST(SROW(M0, M1, M2, M3, bind + 32u), out1 + 32u);
		SST(SROW(M0, M1, M2, M3, bind + 48u), out1 + 48u);
		k = 1;
		if (nbind > 1u)
			SNEXT();
	} else {
		SST(M0, out1);
		SST(M1, out1 + 16u);
		SST(M2, out1 + 32u);
		SST(M3, out1 + 48u);
	}
	int32_t first = (int16_t)RD16(desc + 4u), count = RD16(obj + L->count_at);
	if (first < 0 || first >= count)
		return true;
	__vector float P0 = negz, P1 = negz, P2 = negz, P3 = negz;
	int32_t mparent = 0, last = -2;
	for (int32_t i = first; i < count; ++i) {
		uint32_t d = desc + 16u * (uint32_t)i;
		int32_t parent = (int16_t)RD16(d + 8u);
		bool go = (RD32(bits + 4u * ((uint32_t)parent >> 5)) >> ((uint32_t)parent & 31u)) & 1u;
		if (go && L->enable_at && !RD32(enable + 4u * (uint32_t)i))
			go = false;
		if (go && reach < B2F(RD32(d + 0xcu)))
			go = false;
		if (!go) {
			if ((uint32_t)i == sel && ++k < nbind)
				SNEXT();
			continue;
		}
		if (parent != mparent) {
			if (parent == last) {
				M0 = P0;
				M1 = P1;
				M2 = P2;
				M3 = P3;
			} else {
				uint32_t prow = out0 + 64u * (uint32_t)parent;
				M0 = SLD(prow);
				M1 = SLD(prow + 16u);
				M2 = SLD(prow + 32u);
				M3 = SLD(prow + 48u);
			}
			mparent = parent;
		}
		uint32_t lrow = local + 64u * (uint32_t)i;
		__vector float R0 = SROW(M0, M1, M2, M3, lrow), R1 = SROW(M0, M1, M2, M3, lrow + 16u),
			R2 = SROW(M0, M1, M2, M3, lrow + 32u), R3 = SROW(M0, M1, M2, M3, lrow + 48u);
		last = i;
		uint32_t flags = RD32(d);
		if (__builtin_expect((flags & 0x6000u) != 0, 0)) {
			union { __vector float v[4]; uint32_t u[16]; } T;
			T.v[0] = R0;
			T.v[1] = R1;
			T.v[2] = R2;
			T.v[3] = R3;
			if (!skin_constraint(c, sp - L->frame, L->lr, sp, flags, T.u, constraint))
				return true;
			R0 = T.v[0];
			R1 = T.v[1];
			R2 = T.v[2];
			R3 = T.v[3];
		}
		P0 = R0;
		P1 = R1;
		P2 = R2;
		P3 = R3;
		uint32_t wrow = out0 + 64u * (uint32_t)i, srow = out1 + 64u * (uint32_t)i;
		SST(R0, wrow);
		SST(R1, wrow + 16u);
		SST(R2, wrow + 32u);
		SST(R3, wrow + 48u);
		uint32_t bw = bits + 4u * ((uint32_t)i >> 5);
		WR32(bw, RD32(bw) | 1u << ((uint32_t)i & 31u));
		if (!L->skin) {
		} else if ((uint32_t)i == sel) {
			uint32_t brow = bind + 64u * k;
			SST(SROW(R0, R1, R2, R3, brow), srow);
			SST(SROW(R0, R1, R2, R3, brow + 16u), srow + 16u);
			SST(SROW(R0, R1, R2, R3, brow + 32u), srow + 32u);
			SST(SROW(R0, R1, R2, R3, brow + 48u), srow + 48u);
			if (++k < nbind)
				SNEXT();
		} else {
			SST(R0, srow);
			SST(R1, srow + 16u);
			SST(R2, srow + 32u);
			SST(R3, srow + 48u);
		}
	}
#undef SLD
#undef SST
#undef SSPL
#undef SROW
#undef SNEXT
	return true;
#else
	(void)c;
	(void)v;
	(void)constraint;
	return false;
#endif
}

#define SKIN_CHECKS 300u
static uint32_t g_skin_checks[6], g_skin_diffs[6];

int gow_skin_mode(int v)
{
	if (__atomic_load_n(&g_skin_diffs[v], __ATOMIC_RELAXED))
		return 2;
	return __atomic_load_n(&g_skin_checks[v], __ATOMIC_RELAXED) < SKIN_CHECKS ? 0 : 1;
}

int gow_skin(Cpu *c, int v, void (*constraint)(Cpu *c))
{
	return skin_run(c, v, constraint);
}

/* both, over the same input: the world and skin matrices and the changed bits they wrote */
void gow_skin_verify(Cpu *c, int v, void (*orig)(Cpu *c), void (*constraint)(Cpu *c))
{
	const SkinLayout *L = &g_skin_layout[v];
	uint32_t obj = c->r[0], out0 = c->r[1], out1 = L->skin ? c->r[2] : out0;
	uint32_t count = RD16(obj + L->count_at), bits = obj + L->bits_at, nbits = (count + 31u) / 32u;
	uint32_t wbytes = 64u * (count ? count : 1u), all = 2u * wbytes + 4u * nbits;
	uint8_t *before = malloc(2u * all + 64u), *mine = before ? before + all : 0;
	VfpRegs *vfp = malloc(sizeof *vfp);
	if (!before || !vfp) {
		free(before);
		free(vfp);
		orig(c);
		return;
	}
#define SKIN_AT(k) ((k) < wbytes ? out0 + (k) : (k) < 2u * wbytes ? out1 + (k) - wbytes : bits + (k) - 2u * wbytes)
	for (uint32_t k = 0; k < all; ++k)
		before[k] = RD8(SKIN_AT(k));
	uint32_t r[16];
	for (int k = 0; k < 16; ++k)
		r[k] = c->r[k];
	memcpy(vfp, &c->vfp, sizeof *vfp);
	bool done = skin_run(c, v, constraint);
	if (done) {
		for (uint32_t k = 0; k < all; ++k)
			mine[k] = RD8(SKIN_AT(k));
		for (uint32_t k = 0; k < all; ++k)
			WR8(SKIN_AT(k), before[k]);
		for (int k = 0; k < 16; ++k)
			c->r[k] = r[k];
		memcpy(&c->vfp, vfp, sizeof *vfp);
	}
	orig(c);
	unsigned bad = 0, first_bad = 0xFFFFFFFFu;
	if (done)
		for (uint32_t k = 0; k < all; ++k)
			if (RD8(SKIN_AT(k)) != mine[k]) {
				if (!bad)
					first_bad = k;
				++bad;
			}
#undef SKIN_AT
	free(before);
	free(vfp);
	if (!done)
		return;
	uint32_t n = __atomic_add_fetch(&g_skin_checks[v], 1u, __ATOMIC_RELAXED);
	if (bad) {
		__atomic_add_fetch(&g_skin_diffs[v], 1u, __ATOMIC_RELAXED);
		xsdk_log_write("gow: skin matrices check (%d): %u bytes differ (first at +%u of %u, %u bones); the original from now on",
			v, bad, first_bad, (unsigned)all, (unsigned)count);
	} else if (n == SKIN_CHECKS) {
		xsdk_log_write("gow: skin matrices check (%d): %u calls alike: native from now on", v, SKIN_CHECKS);
	}
}

/* ---- images ---- */
typedef struct {
	uint32_t address;
	char name[60];
} NamedAddress;

static NamedAddress *g_exports;
static uint32_t g_export_count;
static uint32_t g_module_starts[MAX_MODULES];
static int g_module_start_count;
static uint32_t g_process_param;
static uint32_t g_tls_template[3]; /* address, size, block size */

uint32_t gow_vita_export_addr(const char *name)
{
	for (uint32_t i = 0; i < g_export_count; ++i)
		if (!strcmp(g_exports[i].name, name))
			return g_exports[i].address;
	return 0;
}

uint32_t gow_vita_process_param(void)
{
	return g_process_param;
}

/* little-endian fields of the image file, whatever the host */
static bool read_u32(FILE *f, uint32_t *v)
{
	uint8_t b[4];
	if (fread(b, 1, 4, f) != 4)
		return false;
	*v = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
	return true;
}

/* The guest regions images land in: the program at 0x81000000, the modules from 0x82000000 (one 16 MiB slice each,
 * reserved whole and committed as far as the segments need). The variable slots at 0xFFF00000 exist already. */
static const GowGuestRegion *region_for(uint32_t address)
{
	const GowGuestRegion *r = gow_guest_region_find(address);
	if (r)
		return r;
	uint32_t base = address & ~(GOW_GUEST_SLICE_SIZE - 1u);
	const char *name = base == GOW_GUEST_IMAGE_BASE ? "program" : base == 0x82000000u ? "modules" : "image";
	/* address space is scarce on the Xbox 360: the program (code, data, bss) fits in 8 MiB, the modules in 4 */
	uint32_t size = base == GOW_GUEST_IMAGE_BASE ? 8u << 20 : 4u << 20;
	return gow_guest_region_create(name, base, size, 0);
}

/* an imported variable's slot, linked at 0xfff00000: where it is now (guest_memory.h) */
static uint32_t moved(uint32_t address)
{
	return address >= GOW_GUEST_LINKED_VAR_BASE && address - GOW_GUEST_LINKED_VAR_BASE < GOW_GUEST_VAR_SIZE ?
		address - GOW_GUEST_LINKED_VAR_BASE + GOW_GUEST_VAR_BASE : address;
}

/* the collection menu's credits (the launcher's credits.cpp): a table of {text, three floats} from 0x810862F8, one
 * line each; a text's '\n' starts another line in the same style. The port's own credit goes under Sanzaru's line, a
 * second line of it, the pt-BR dub's (from the PS2 discs) on the same line: no text of the original has more than one
 * '\n', and the console stopped after the credits with a third line. The text in memory of its own, the entry pointed at
 * it. Only when the entry and its text are the expected ones (the collection's eboot) */
static uint32_t g_image_end; /* the program's image's end (0x81000000 on), as loaded */
static void add_port_credit(void)
{
	static const char old_text[] = "PlayStation^Vita Development by Sanzaru Games, Inc.";
	static const char new_text[] = "PlayStation^Vita Development by Sanzaru Games, Inc.\nXbox 360 Port by rogerzinho9 - Dublagem BR Ver. PS2 by Darlan War";
	const uint32_t entry = 0x810866F0u, text = 0x81073784u; /* the collection's credits table, 3rd entry */
	if (!region_for(entry) || !region_for(text))
		return;
	uint32_t *slot = gow_guest_host_ptr(entry, 4);
	const char *was = gow_guest_host_ptr(text, sizeof old_text);
	if (!slot || !was || memcmp(was, old_text, sizeof old_text))
		return; /* (another program: a game's own image) */
	if (GOW_LE32(*slot) != text) {
		const char *now = gow_guest_host_ptr(GOW_LE32(*slot), sizeof new_text);
		if (now && !memcmp(now, new_text, sizeof new_text))
			return; /* (the image loaded again over memory that kept the line) */
		xsdk_log_write("vita: credits: Sanzaru's line not where expected (slot holds 0x%08X)", (unsigned)GOW_LE32(*slot));
		return;
	}
	uint32_t a = gow_guest_alloc(sizeof new_text, 16);
	if (!a && g_image_end) {
		/* (no heap yet) past the image, in the program's own 8 MiB, where nothing of the game lies */
		a = (g_image_end + 0xFFFu) & ~0xFFFu;
		const GowGuestRegion *r = region_for(a);
		if (!r || !gow_guest_region_commit(r, a + 0x1000u - r->base))
			a = 0;
	}
	char *to = a ? gow_guest_host_ptr(a, sizeof new_text) : 0;
	if (!to) {
		xsdk_log_write("vita: credits: no memory for the port's line");
		return;
	}
	memcpy(to, new_text, sizeof new_text);
	*slot = GOW_LE32(a);
	xsdk_log_write("vita: credits: the port's line added under Sanzaru's (text at 0x%08X)", (unsigned)a);
}

bool gow_vita_load_image(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		xsdk_log_write("vita: can't open image %s", path);
		return false;
	}
	setvbuf(f, 0, _IOFBF, 64u << 10); /* (stdio's own buffer is a trip to the USB stick every KB or so) */
	char magic[4];
	uint32_t count;
	if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "VRIM", 4) || !read_u32(f, &count)) {
		xsdk_log_write("vita: %s is not a VRIM image", path);
		fclose(f);
		return false;
	}
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t address, size, has_bytes;
		if (!read_u32(f, &address) || !read_u32(f, &size) || !read_u32(f, &has_bytes))
			goto truncated;
		address = moved(address);
		const GowGuestRegion *r = region_for(address);
		if (!r || !gow_guest_region_commit(r, address + size - r->base)) {
			xsdk_log_write("vita: %s: no guest memory for 0x%08X +0x%X", path, (unsigned)address, (unsigned)size);
			fclose(f);
			return false;
		}
		if (has_bytes && fread(gow_guest_host_ptr(address, size), 1, size, f) != size)
			goto truncated;
		if ((address & ~(GOW_GUEST_SLICE_SIZE - 1u)) == GOW_GUEST_IMAGE_BASE && address + size > g_image_end)
			g_image_end = address + size;
		xsdk_log_write("vita: %s: 0x%08X +0x%06X%s", path, (unsigned)address, (unsigned)size,
			has_bytes ? "" : " (zero)");
	}
	char tag[4];
	while (fread(tag, 1, 4, f) == 4) {
		if (!memcmp(tag, "TLS", 4)) {
			for (int k = 0; k < 3; ++k)
				if (!read_u32(f, &g_tls_template[k]))
					goto truncated;
			xsdk_log_write("vita: TLS template 0x%08X, 0x%X bytes, block 0x%X", (unsigned)g_tls_template[0],
				(unsigned)g_tls_template[1], (unsigned)g_tls_template[2]);
		} else if (!memcmp(tag, "EXPT", 4) || !memcmp(tag, "VARS", 4)) {
			bool exports = !memcmp(tag, "EXPT", 4);
			uint32_t n;
			if (!read_u32(f, &n))
				goto truncated;
			if (exports) {
				NamedAddress *grown = realloc(g_exports, (g_export_count + n) * sizeof *g_exports);
				if (!grown)
					goto truncated;
				g_exports = grown;
			}
			for (uint32_t k = 0; k < n; ++k) {
				NamedAddress e;
				if (!read_u32(f, &e.address) || fread(e.name, 1, 60, f) != 60)
					goto truncated;
				e.name[59] = 0;
				if (exports)
					g_exports[g_export_count++] = e;
				else
					gow_hle_import_var(e.name, moved(e.address));
			}
			xsdk_log_write("vita: %s: %u %s", path, (unsigned)n, exports ? "exports" : "imported variables");
		} else if (!memcmp(tag, "PPRM", 4)) {
			if (!read_u32(f, &g_process_param))
				goto truncated;
		} else if (!memcmp(tag, "MSTA", 4)) {
			uint32_t a;
			if (!read_u32(f, &a))
				goto truncated;
			if (g_module_start_count < MAX_MODULES)
				g_module_starts[g_module_start_count++] = a;
		} else {
			break;
		}
	}
	fclose(f);
	add_port_credit();
	return true;
truncated:
	xsdk_log_write("vita: %s is truncated", path);
	fclose(f);
	return false;
}

static uint32_t tls_size(void) { return g_tls_template[2] > 0x4000u ? g_tls_template[2] : 0x4000u; }

void gow_vita_tls_free(uint32_t block) { gow_guest_free(block, tls_size()); }

uint32_t gow_vita_tls_block(void)
{
	uint32_t size = tls_size();
	uint32_t a = gow_guest_alloc(size, 64);
	if (a && g_tls_template[1]) {
		uint8_t *dst = gow_guest_host_ptr(a, g_tls_template[1]);
		const uint8_t *src = gow_guest_host_ptr(g_tls_template[0], g_tls_template[1]);
		if (dst && src)
			memcpy(dst, src, g_tls_template[1]);
	}
	return a;
}

/* ---- stopping ---- */
/* Each host thread running guest code has a place to unwind to: the boot sequence for the main thread, the thread
 * trampoline for the others (hle_thread.c). */
static __thread jmp_buf *t_unwind;
static __thread char t_reason[256];
static __thread uint32_t t_exit_status;

/* sceKernelExitThread: unwind the current guest thread (or module_start) with a status */
void gow_vita_exit_thread(uint32_t status)
{
	t_exit_status = status;
	if (t_unwind)
		longjmp(*t_unwind, 2);
	gow_vita_stop("sceKernelExitThread with nothing to return to");
}
static jmp_buf g_stop;
static char g_stop_reason[256];

jmp_buf **gow_vita_unwind_slot(void)
{
	return &t_unwind;
}

const char *gow_vita_stop_reason(void)
{
	return t_reason;
}

/* the last system calls, for the log when the guest stops: RING_EACH of each thread (its slot in g_last), each thread
 * writing only its own, a cache line apart: one ring shared by all, its index taken atomically, moved its line between
 * the console's cores on every call (thousands a frame from Render alone) */
#define RING 48u
#define RING_EACH 8u
#define RING_THREADS 64u
typedef struct {
	const char *name;
	uint32_t r0, r1, r2, r3, lr;
	uint64_t k;
} RingCall;
static struct {
	RingCall call[RING_EACH];
	uint32_t next;
} __attribute__((aligned(128))) g_ring[RING_THREADS];

static void ring_dump(void);
void gow_vita_ring_dump(void) { ring_dump(); }

static void ring_dump(void)
{
	xsdk_log_write("vita: the last system calls before the stop:");
	/* the RING latest of all threads' (k approximate across threads), oldest first */
	const RingCall *pick[RING];
	uint32_t n = 0;
	for (uint32_t t = 0; t < RING_THREADS; ++t)
		for (uint32_t i = 0; i < RING_EACH; ++i) {
			const RingCall *r = &g_ring[t].call[i];
			if (!r->name)
				continue;
			if (n < RING) {
				pick[n++] = r;
				continue;
			}
			uint32_t low = 0;
			for (uint32_t j = 1; j < n; ++j)
				if (pick[j]->k < pick[low]->k)
					low = j;
			if (r->k > pick[low]->k)
				pick[low] = r;
		}
	for (uint32_t i = 0; i < n; ++i)
		for (uint32_t j = i + 1; j < n; ++j)
			if (pick[j]->k < pick[i]->k) {
				const RingCall *x = pick[i];
				pick[i] = pick[j];
				pick[j] = x;
			}
	for (uint32_t i = 0; i < n; ++i)
		xsdk_log_write("vita:   %6u %-36s %08X %08X %08X %08X lr %08X", (unsigned)pick[i]->k, pick[i]->name,
			(unsigned)pick[i]->r0, (unsigned)pick[i]->r1, (unsigned)pick[i]->r2, (unsigned)pick[i]->r3,
			(unsigned)pick[i]->lr);
}

void gow_vita_stop(const char *format, ...)
{
	va_list ap;
	va_start(ap, format);
	vsnprintf(t_reason, sizeof t_reason, format, ap);
	va_end(ap);
	xsdk_log_write("vita: STOP: %s", t_reason);
#if defined(__PPC__) && defined(__BIG_ENDIAN__)
	{
		/* who called: the return addresses up the stack (powerpc-xsdk-elf-nm on the build's executable names them) */
		const uint32_t *sp = __builtin_frame_address(0);
		char line[200];
		size_t n = 0;
		for (int i = 0; i < 16 && sp && !((uintptr_t)sp & 15u) && n < sizeof line - 10u; ++i) {
			const uint32_t *up = (const uint32_t *)(uintptr_t)sp[0];
			if (up <= sp || up - sp > (1 << 18))
				break;
			n += (size_t)snprintf(line + n, sizeof line - n, " %08X", (unsigned)up[1]);
			sp = up;
		}
		xsdk_log_write("vita: STOP: called from%s", n ? line : " ?");
	}
#endif
	ring_dump();
	gow_vita_status_set("STOP: %.150s", t_reason);
	if (t_unwind)
		longjmp(*t_unwind, 1);
	abort();
}

/* ---- calls out of recompiled code ---- */
static uint64_t g_import_calls; /* (approximate across threads) */
#define LOG_FIRST_CALLS 400u
/* the last call of each thread that made one (gow_vita_dump_threads: where each is when the game stops drawing) */
enum { LAST_SLOTS = 64 };
typedef struct {
	const char *thread, *call;
	uint32_t r0, r1, r2, r3, lr, mutex_id;
	uint64_t k;
} __attribute__((aligned(128))) LastCall; /* a cache line each: one thread writes it */
static LastCall g_last[LAST_SLOTS];
uint32_t g_trace_calls; /* calls still to log one by one (set when the game opens its sound bank: where the console stopped) */
static uint32_t g_last_count;

uint64_t gow_vita_import_calls(void)
{
	return g_import_calls;
}

/* the plain memory/string functions: the host's are faster with the same result */
static bool host_preferred(const char *n)
{
	static const char *const fast[] = {"memcpy", "memmove", "memset", "memcmp", "memchr", "strlen", "strcmp", "strncmp",
		"strcpy", "strncpy", "strchr", "strrchr", "sceClibMemcpy", "sceClibMemset", "sceClibMemmove", "__tls_get_addr",
		0};
	for (int i = 0; fast[i]; ++i)
		if (!strcmp(fast[i], n))
			return true;
	return false;
}

#define RESOLVE_SLOTS 4096u
static pthread_mutex_t g_resolve_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	uint32_t stub;
	const char *name;
	GowHleFn fn;
	uint32_t target;
	GuestFnQ direct; /* recompiled code to call straight away: an export's, or a function reached by pointer */
	bool known, said;
} g_resolved[RESOLVE_SLOTS];

/* the main thread's calls through stubs (system calls, and other modules' functions such as libc's), by slot: only the
 * main thread writes them; gow_vita_log_main_calls (the "gow: times" line's caller) reads and clears them, racing it
 * harmlessly. To see what the game's logic spends its frame on besides its own code. */
static uint32_t g_main_calls[RESOLVE_SLOTS];
/* (only in a build made to measure: each call asked for a thread-local variable, a function call on this toolchain) */
#if defined(GOW_PROFILE)
static __thread int t_is_main = -1;
static void prof_register(void);
#define COUNT_MAIN_CALL(h) do { \
	if (__builtin_expect(t_is_main < 0, 0)) { \
		t_is_main = !strcmp(gow_hle_thread_name(), "main"); \
		prof_register(); \
	} \
	if (t_is_main) \
		g_main_calls[(h)]++; \
} while (0)
#else
#define COUNT_MAIN_CALL(h) ((void)(h))
#endif

/* ---- the sampling profiler ----
 * Every recompiled function writes its guest address to its hardware thread's gow_prof_hw word when it starts and after each call it makes returns
 * (tools/prof_marks.py). A thread on hardware thread 5 (core 2's second thread, beside sound) reads the main and Render
 * threads' words about 1000 times a second and counts them by function; every 10 seconds the log gets each thread's
 * functions that took the most samples ("gow: profile main: 12.3% 81012345 ..."; the names are gow1_/gow2_/fn_ and the
 * address). The game's threads only store; the reads are the sampler's. */
uint32_t gow_prof_hw[8 * 32] __attribute__((aligned(128)));
#define PROF_SLOTS 8192u
typedef struct {
	uint32_t at[PROF_SLOTS], n[PROF_SLOTS], total, other;
} ProfTable;
static ProfTable g_prof[2];
static volatile uint32_t *volatile g_prof_word[2]; /* main's and Render's gow_prof_at */

static void prof_count(ProfTable *t, uint32_t at)
{
	t->total++;
	uint32_t h = (at * 2654435761u) >> 19;
	for (unsigned probe = 0; probe < 32u; ++probe, h = (h + 1u) & (PROF_SLOTS - 1u)) {
		if (t->at[h] == at) {
			t->n[h]++;
			return;
		}
		if (!t->n[h]) {
			t->at[h] = at;
			t->n[h] = 1;
			return;
		}
	}
	t->other++;
}

static void prof_log(const char *thread, ProfTable *t)
{
	if (!t->total)
		return;
	enum { TOP = 24 };
	uint32_t best[TOP] = {0}, at[TOP] = {0};
	for (uint32_t i = 0; i < PROF_SLOTS; ++i) {
		uint32_t n = t->n[i];
		if (!n)
			continue;
		for (int k = 0; k < TOP; ++k)
			if (n > best[k]) {
				for (int j = TOP - 1; j > k; --j) {
					best[j] = best[j - 1];
					at[j] = at[j - 1];
				}
				best[k] = n;
				at[k] = t->at[i];
				break;
			}
	}
	for (int line = 0; line < TOP; line += 8) {
		char text[600];
		int len = snprintf(text, sizeof text, "gow: profile %s (%u samples)%s:", thread, (unsigned)t->total,
			line ? " more" : "");
		for (int k = line; k < line + 8 && best[k]; ++k) {
			const char *call = (at[k] >> 28) == 0xFu && (at[k] & 0x0FFFFFFFu) < RESOLVE_SLOTS ?
				g_resolved[at[k] & 0x0FFFFFFFu].name : 0;
			if (call)
				len += snprintf(text + len, sizeof text - (size_t)len, " %.1f%% %.40s", 100.0 * best[k] / t->total, call);
			else
				len += snprintf(text + len, sizeof text - (size_t)len, " %.1f%% %08X", 100.0 * best[k] / t->total,
					(unsigned)at[k]);
		}
		xsdk_log_write("%s", text);
	}
	memset(t, 0, sizeof *t);
}

static __attribute__((unused)) uint32_t prof_main(void *unused)
{
	(void)unused;
	uint32_t ticks = 0;
	for (;;) {
		xsdk_thread_sleep(1);
		for (int i = 0; i < 2; ++i) {
			volatile uint32_t *w = g_prof_word[i];
			if (w)
				prof_count(&g_prof[i], *w);
		}
		if (++ticks % 10000u == 0) {
			prof_log("main", &g_prof[0]);
			prof_log("Render", &g_prof[1]);
		}
	}
	return 0;
}

static __attribute__((unused)) void prof_register(void)
{
#if defined(GOW_PROFILE)
	const char *name = gow_hle_thread_name();
	int which = !strcmp(name, "main") ? 0 : !strcmp(name, "Render") ? 1 : -1;
	if (which < 0)
		return;
	g_prof_word[which] = &gow_prof_hw[gow_prof_slot()];
	static volatile uint32_t started;
	if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL) == 0u) {
		HANDLE t;
		if (NT_SUCCESS(xsdk_thread_create_on(&t, 64u * 1024u, prof_main, 0, 5u)))
			xsdk_log_write("gow: sampling profiler started (main and Render, about 1000 samples a second)");
	}
#endif
}

void gow_vita_log_main_calls(double frames)
{
	if (frames < 1.0)
		return;
	uint32_t top[6] = {0}, total = 0;
	int at[6] = {-1, -1, -1, -1, -1, -1};
	for (int i = 0; i < (int)RESOLVE_SLOTS; ++i) {
		uint32_t n = g_main_calls[i];
		if (!n)
			continue;
		g_main_calls[i] = 0;
		total += n;
		for (int k = 0; k < 6; ++k)
			if (n > top[k]) {
				for (int j = 5; j > k; --j) {
					top[j] = top[j - 1];
					at[j] = at[j - 1];
				}
				top[k] = n;
				at[k] = i;
				break;
			}
	}
	if (!total)
		return;
	char line[512];
	int len = snprintf(line, sizeof line, "gow: main thread calls per frame: %.0f;", (double)total / frames);
	for (int k = 0; k < 6 && at[k] >= 0 && len < (int)sizeof line - 80; ++k) {
		const char *name = g_resolved[at[k]].name;
		if (name)
			len += snprintf(line + len, sizeof line - (size_t)len, " %s %.0f", name, (double)top[k] / frames);
		else
			len += snprintf(line + len, sizeof line - (size_t)len, " fn %08X %.0f", (unsigned)g_resolved[at[k]].stub,
				(double)top[k] / frames);
	}
	xsdk_log_write("%s", line);
}

/* is the slot's entry written? (*h then reads it whole.) On the PowerPC the index is made to depend on the flag, which
 * orders the loads without the isync (the pipeline emptied) of an acquire load at every call */
static inline bool resolved_at(uint32_t *h)
{
#if defined(__PPC__) || defined(__powerpc__)
	uint32_t known = __atomic_load_n(&g_resolved[*h].known, __ATOMIC_RELAXED), zero;
	__asm__("xor %0,%1,%1" : "=r"(zero) : "r"(known));
	*h += zero;
	return known != 0;
#else
	return __atomic_load_n(&g_resolved[*h].known, __ATOMIC_ACQUIRE);
#endif
}

/* ---- the short way for the calls made thousands of times a frame ----
 * A draw is some 25 system calls (its state, its textures' modes, its programs), 25000 a frame in a fight, each small:
 * finding it, its counts and its records took longer than the call. Those that never wait, and the functions of other
 * modules, are kept here by stub once resolved, with no count or record: one pair read at once, so the two always
 * belong together. The last call in the log's thread dump is the last of the others. */
#define QUICK_SLOTS 2048u
#if defined(__PPC__) || defined(__powerpc__)
typedef uint64_t QuickPair; /* stub, function (bit 0: recompiled code) */
static inline uint32_t quick_stub(QuickPair q) { return (uint32_t)(q >> 32); }
static inline bool quick_guest(QuickPair q) { return q & 1u; }
static inline uintptr_t quick_function(QuickPair q) { return (uint32_t)q & ~1u; }
static inline QuickPair quick_pair(uint32_t stub, uintptr_t f, bool guest) { return (uint64_t)stub << 32 | f | guest; }
#else
typedef struct { /* (the PC tests) */
	uint64_t f, stub; /* (written in this order; once) */
} QuickPair __attribute__((aligned(16)));
static inline uint32_t quick_stub(QuickPair q) { return (uint32_t)q.stub; }
static inline bool quick_guest(QuickPair q) { return q.stub >> 32; }
static inline uintptr_t quick_function(QuickPair q) { return (uintptr_t)q.f; }
static inline QuickPair quick_pair(uint32_t stub, uintptr_t f, bool guest) { return (QuickPair){f, stub | (uint64_t)guest << 32}; }
#endif
static QuickPair g_quick[QUICK_SLOTS] __attribute__((aligned(128)));
/* a module's stubs lie 16 bytes apart in a row; the modules (by the address's top byte) are set apart */
static inline uint32_t quick_slot(uint32_t stub) { return ((stub >> 4) + (stub >> 24) * 0x155u) % QUICK_SLOTS; }

static void quick_keep(uint32_t h)
{
	static const char *const calls[] = {"sceGxmSet", "sceGxmTextureSet", "sceGxmTextureGet", "sceGxmReserve", "sceGxmDraw",
		"sceGxmShaderPatcherCreateVertexProgram", "sceGxmShaderPatcherCreateFragmentProgram",
		"sceGxmShaderPatcherGetProgramFromId", "sceKernelGetProcessTimeWide", "sceKernelLockLwMutex",
		"sceKernelTryLockLwMutex", "sceKernelUnlockLwMutex", "memcpy", "memmove", "memset", "memcmp", "strlen", "strcmp",
		"strncmp", 0};
	uintptr_t f = 0;
#if defined(GOW_PROFILE)
	return;
#elif defined(GOW_GXM_TRACE)
	if (getenv("GOW_TRACE_IMPORTS"))
		return;
#endif
	if (g_trace_calls)
		return;
	if (g_resolved[h].direct) {
		f = (uintptr_t)g_resolved[h].direct;
	} else if (g_resolved[h].fn) {
		for (int i = 0; calls[i] && !f; ++i)
			if (!strncmp(g_resolved[h].name, calls[i], strlen(calls[i])))
				f = (uintptr_t)g_resolved[h].fn;
	}
	/* (the first there stays: two that took turns would both go the long way) */
	QuickPair *q = &g_quick[quick_slot(g_resolved[h].stub)];
	if (!f || quick_function(*(volatile QuickPair *)q))
		return;
	pthread_mutex_lock(&g_resolve_lock);
	if (!quick_function(*q))
		*(volatile QuickPair *)q = quick_pair(g_resolved[h].stub, f, g_resolved[h].direct != 0);
	pthread_mutex_unlock(&g_resolve_lock);
}

static __attribute__((noinline)) void call_external(Cpu *c, uint32_t stub);

void recomp_call_external(Cpu *c, uint32_t stub)
{
	const QuickPair q = *(volatile QuickPair *)&g_quick[quick_slot(stub)];
	if (__builtin_expect(quick_stub(q) == stub, 1)) {
		const uintptr_t f = quick_function(q);
		if (quick_guest(q))
			gow_call_q(c, (GuestFnQ)f);
		else
			((GowHleFn)f)(c);
		return;
	}
	call_external(c, stub);
}

static __attribute__((noinline)) void call_external(Cpu *c, uint32_t stub)
{
	/* the stub's resolution, cached: names were looked up on every call (a twelfth of the game's time) */
	int hit = -1;
	{
		uint32_t h = (stub >> 1) & (RESOLVE_SLOTS - 1u);
		for (unsigned probe = 0; probe < 8u; ++probe, h = (h + 1u) & (RESOLVE_SLOTS - 1u)) {
			if (!resolved_at(&h))
				break;
			if (g_resolved[h].stub == stub && g_resolved[h].direct) {
				COUNT_MAIN_CALL(h);
				quick_keep(h);
				gow_call_q(c, g_resolved[h].direct);
				return;
			}
			if (g_resolved[h].stub == stub && g_resolved[h].name) {
				hit = (int)h;
				break;
			}
			if (g_resolved[h].stub == stub)
				break;
		}
	}
	const char *name;
	uint32_t h;
	if (hit >= 0) {
		h = (uint32_t)hit;
		name = g_resolved[h].name;
		goto resolved;
	}
	name = recomp_import_name(stub);
	if (!name) {
		/* another module's function, reached through a pointer */
		GuestFnQ f = recomp_lookup(stub & ~1u);
		if (f) {
			pthread_mutex_lock(&g_resolve_lock);
			uint32_t h = (stub >> 1) & (RESOLVE_SLOTS - 1u);
			while (g_resolved[h].known && g_resolved[h].stub != stub)
				h = (h + 1u) & (RESOLVE_SLOTS - 1u);
			if (!g_resolved[h].known) {
				g_resolved[h].stub = stub;
				g_resolved[h].direct = f;
				__atomic_store_n(&g_resolved[h].known, true, __ATOMIC_RELEASE);
			}
			pthread_mutex_unlock(&g_resolve_lock);
			gow_call_q(c, f);
			return;
		}
		gow_vita_stop("call to 0x%08X: neither recompiled code nor an import (lr 0x%08X)", (unsigned)stub,
			(unsigned)c->r[14]);
	}
	pthread_mutex_lock(&g_resolve_lock);
	h = (stub >> 1) & (RESOLVE_SLOTS - 1u);
	while (g_resolved[h].known && g_resolved[h].stub != stub)
		h = (h + 1u) & (RESOLVE_SLOTS - 1u);
	if (!g_resolved[h].known) {
		GowHleFn fn = gow_hle_find(name);
		uint32_t target = fn && host_preferred(name) ? 0 : gow_vita_export_addr(name);
		g_resolved[h].stub = stub;
		g_resolved[h].name = name;
		g_resolved[h].fn = target ? 0 : fn;
		g_resolved[h].target = target;
		g_resolved[h].direct = target ? recomp_lookup(target & ~1u) : 0;
		__atomic_store_n(&g_resolved[h].known, true, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&g_resolve_lock);
resolved:;
	COUNT_MAIN_CALL(h);
	quick_keep(h);
	GOW_PROF(0xF0000000u | h); /* (the profiler: inside this system call, until the caller's next mark) */
	/* the count kept by each thread and added to the shared one 64 at a time (written on every call, its line went
	 * between the cores each time); k is approximate across threads, as it was */
	static __thread uint32_t pending;
	uint64_t k = g_import_calls + ++pending;
	if (pending == 64u) {
		g_import_calls += 64u;
		pending = 0;
	}
	static __thread int slot = -1;
	{
		/* each thread's last call, for the watchdog's dump (gow_vita_dump_threads) */
		if (slot < 0) {
			uint32_t i = __atomic_fetch_add(&g_last_count, 1u, __ATOMIC_RELAXED);
			slot = i < LAST_SLOTS ? (int)i : LAST_SLOTS - 1;
			g_last[slot].thread = gow_hle_thread_name();
			g_last[slot].mutex_id = gow_hle_thread_mutex_id();
		}
		LastCall *l = &g_last[slot];
		l->call = name;
		l->r0 = c->r[0], l->r1 = c->r[1], l->r2 = c->r[2], l->r3 = c->r[3], l->lr = c->r[14];
		l->k = k;
	}
	if ((k & 0x3FFu) == 0)
		gow_vita_status_set("Menu running: %u system calls, last %.60s", (unsigned)k, name);
	if (g_resolved[h].target) {
		GuestFnQ f = recomp_lookup(g_resolved[h].target & ~1u);
		if (!f)
			gow_vita_stop("%s: export 0x%08X is not recompiled code", name, (unsigned)g_resolved[h].target);
		gow_call_q(c, f);
		return;
	}
	{
		RingCall *r = &g_ring[slot].call[g_ring[slot].next++ % RING_EACH];
		r->name = name;
		r->r0 = c->r[0];
		r->r1 = c->r[1];
		r->r2 = c->r[2];
		r->r3 = c->r[3];
		r->lr = c->r[14];
		r->k = k;
	}
	if (k <= LOG_FIRST_CALLS || (g_trace_calls && __atomic_sub_fetch(&g_trace_calls, 1u, __ATOMIC_RELAXED) < 100000u))
		xsdk_log_write("vita: %5u %-36s %08X %08X %08X %08X lr %08X%s", (unsigned)k, name, (unsigned)c->r[0],
			(unsigned)c->r[1], (unsigned)c->r[2], (unsigned)c->r[3], (unsigned)c->r[14],
			g_resolved[h].fn ? "" : "  (stub)");
#ifdef GOW_GXM_TRACE
	{
		/* host trace: the calls whose names start with GOW_TRACE_IMPORTS, with their arguments and result */
		static const char *want;
		static int init;
		static unsigned traced;
		if (!init) {
			init = 1;
			want = getenv("GOW_TRACE_IMPORTS");
		}
		if (want && !strncmp(name, want, strlen(want)) && traced < 200000u) {
			uint32_t a0 = c->r[0], a1 = c->r[1], a2 = c->r[2], a3 = c->r[3];
			if (g_resolved[h].fn)
				g_resolved[h].fn(c);
			else
				c->r[0] = gow_hle_stub_result(name);
			traced++;
			xsdk_log_write("trace: %s(%08X, %08X, %08X, %08X) -> %08X lr %08X", name, (unsigned)a0, (unsigned)a1,
				(unsigned)a2, (unsigned)a3, (unsigned)c->r[0], (unsigned)c->r[14]);
			return;
		}
	}
#endif
	if (g_resolved[h].fn) {
		g_resolved[h].fn(c);
		return;
	}
	uint32_t result = gow_hle_stub_result(name);
	if (!g_resolved[h].said) {
		g_resolved[h].said = true;
		xsdk_log_write("vita: import %s not implemented: returns 0x%X (first call from lr 0x%08X)", name,
			(unsigned)result, (unsigned)c->r[14]);
	}
	c->r[0] = result;
}

void recomp_unimplemented(Cpu *c, uint32_t address)
{
	gow_vita_stop("instruction not translated at 0x%08X (lr 0x%08X)", (unsigned)address, (unsigned)c->r[14]);
}

void recomp_enter(Cpu *c, uint32_t address)
{
	(void)c;
	(void)address;
}

void recomp_trace(Cpu *c, uint32_t address)
{
	(void)c;
	(void)address;
}

uint32_t gow_vita_call(Cpu *parent, uint32_t address, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
	GuestFnQ f = recomp_lookup(address & ~1u);
	if (!f)
		gow_vita_stop("guest call to 0x%08X: not recompiled code", (unsigned)address);
	Cpu n = *parent;
	n.r[0] = a0;
	n.r[1] = a1;
	n.r[2] = a2;
	n.r[3] = a3;
	n.r[13] = (parent->r[13] - 512u) & ~7u;
	n.r[14] = 0xfffffffeu;
	gow_call_q(&n, f);
	return n.r[0];
}

/* ---- boot ---- */
bool gow_vita_runtime_init(void)
{
	xsdk_log_write("vita: %d recompiled modules linked", g_module_count);
	for (int i = 0; i < g_module_count; ++i)
		xsdk_log_write("vita:   %s", g_modules[i].name);
	return g_module_count > 0;
}

static Cpu g_main;

/* The Vita runs its threads with FPSCR.FZ: denormals are 0. The Xenon's FPU does it with the FPSCR's NI bit, kept for
 * each thread: called at the start of every thread that runs the game's code, whose vector math (rt.h's FZN) no longer
 * tests each value for it. Said once in the log, with what the FPU did with a denormal result: if it keeps them, they
 * only go on as the tiny numbers they are (comparisons and reciprocal estimates still flush theirs). */
void gow_fp_mode(void)
{
#if defined(__PPC__) || defined(__powerpc__)
	__asm__ volatile("mtfsb1 29" ::: "memory");
#elif defined(GOW_HW_FLUSH) && defined(__SSE2__)
	if (!getenv("GOW_KEEP_DENORMALS")) /* (the PC's test of both cases) */
		__builtin_ia32_ldmxcsr(__builtin_ia32_stmxcsr() | 0x8040u);
#endif
	static uint32_t said;
	if (__atomic_exchange_n(&said, 1u, __ATOMIC_RELAXED) == 0u) {
		volatile float a = 1e-30f, b = 1e-10f, r = a * b;
		xsdk_log_write("gow: FPU: denormal results %s", r == 0.f ? "flushed to 0 (as on the Vita)" : "kept");
	}
}

static uint32_t run_entry(const char *what, uint32_t entry, uint32_t stack_bytes)
{
	GuestFnQ f = recomp_lookup(entry & ~1u);
	if (!f)
		gow_vita_stop("%s 0x%08X is not recompiled code", what, (unsigned)entry);
	uint32_t stack = gow_guest_alloc(stack_bytes, 4096);
	if (!stack)
		gow_vita_stop("no guest memory for the %s stack", what);
	Cpu c = g_main;
	memset(c.r, 0, sizeof c.r);
	c.r[13] = stack + stack_bytes - 16u;
	c.r[14] = 0xfffffffeu;
	c.fpscr = 0x03000000u; /* RunFast, as the Vita runs user code */
	gow_fp_mode();
	xsdk_log_write("vita: %s 0x%08X starts", what, (unsigned)entry);
	gow_vita_status_set("Running %s 0x%08X", what, (unsigned)entry);
	/* On the Vita each module_start runs on a thread of its own, which may end with sceKernelExitThread: that
	 * unwinds to here (2) with the status in r0; any other stop goes on to the boot sequence (1). */
	jmp_buf here, *outer = t_unwind;
	t_unwind = &here;
	int how = setjmp(here);
	if (how == 0) {
		gow_call_q(&c, f);
	} else if (how == 1) {
		t_unwind = outer;
		longjmp(*outer, 1);
	} else {
		c.r[0] = t_exit_status;
	}
	t_unwind = outer;
	xsdk_log_write("vita: %s 0x%08X returned 0x%08X after %u import calls", what, (unsigned)entry,
		(unsigned)c.r[0], (unsigned)g_import_calls);
	return c.r[0];
}

int gow_vita_boot(uint32_t program_entry)
{
	memset(&g_main, 0, sizeof g_main);
	recomp_tpidruro = gow_vita_tls_block();
	gow_hle_init(&g_main);
	t_unwind = &g_stop;
	if (setjmp(g_stop)) {
		t_unwind = 0;
		snprintf(g_stop_reason, sizeof g_stop_reason, "%s", t_reason);
		xsdk_log_write("vita: stopped after %u import calls: %s", (unsigned)g_import_calls, g_stop_reason);
		return 1;
	}
	for (int i = 0; i < g_module_start_count; ++i)
		run_entry("module_start", g_module_starts[i], 0x10000u);
	run_entry("program module_start", program_entry, 1u << 20);
	t_unwind = 0;
	return 0;
}

void gow_vita_dump_threads(const char *why)
{
	uint32_t n = __atomic_load_n(&g_last_count, __ATOMIC_RELAXED);
	if (n > LAST_SLOTS)
		n = LAST_SLOTS;
	uint64_t now = g_import_calls;
	xsdk_log_write("vita: threads (%s): %u, %llu system calls so far; each one's last call:", why, (unsigned)n,
		(unsigned long long)now);
	for (uint32_t i = 0; i < n; ++i) {
		const LastCall *l = &g_last[i];
		xsdk_log_write("vita:   %-24s (id %u) %-34s %08X %08X %08X %08X lr %08X (%llu calls ago)", l->thread ? l->thread : "?",
			(unsigned)l->mutex_id, l->call ? l->call : "?", (unsigned)l->r0, (unsigned)l->r1, (unsigned)l->r2,
			(unsigned)l->r3, (unsigned)l->lr, (unsigned long long)(now > l->k ? now - l->k : 0));
	}
	xsdk_log_write("vita: mutexes held:");
	gow_hle_dump_mutexes();
}

/* ---- the particles, native (tools/recomp_hooks.py particle_hooks) ----
 * gow1_81118b58 and gow2_8114ebb4 (the same instructions) make one particle of a system: its random values, its place
 * and colours at its age, then its sprite. God of War II's console log of 17 December has the Particle Thread busy 16
 * to 28 ms in the scenes under 27 fps, with the main thread waiting for it. Two parts went through memory for each
 * number, which on Xenon waits for every store to be read back:
 *
 * gow_particle_random, the random values: for each of 8 slots used (descriptor +0x30), value = base + state * range,
 * four lanes, and the state steps, x = (x * 65536 * 75 mod 65537) / 65536 a lane; then for each of 8 more (+0x40) only
 * the last lane is kept. Here in floats all along: x * 65536 is an integer up to 65536, times 75 under 2^24, so every
 * step is exact.
 * gow_particle_eval, the values at the particle's age: for each of 8 slots a function by its kind, the common ones
 * here (constant, speed, speed and acceleration, with the previous frame's too, product). It stops at another kind,
 * which the game's code does, and goes on after it.
 *
 * Each call's first 2000 are checked against the same arithmetic a float at a time; a difference leaves them to the
 * original. */
static uint32_t g_part_checks[2], g_part_bad;

static float part_f(uint32_t a)
{
	uint32_t b = RD32(a);
	float f;
	memcpy(&f, &b, 4);
	return f;
}
static bool part_same(uint32_t a, float want)
{
	float got = part_f(a);
	return got == want || (got != got && want != want) || (__builtin_fabsf(got) < 1.2e-38f && __builtin_fabsf(want) < 1.2e-38f);
}
static void part_checked(int which, uint32_t bad)
{
	static const char *const name[2] = {"random values", "motion"};
	if (bad) {
		__atomic_store_n(&g_part_bad, 1u, __ATOMIC_RELAXED);
		xsdk_log_write("gow: particles' %s check: %u values differ: the original from now on", name[which], (unsigned)bad);
	} else if (__atomic_add_fetch(&g_part_checks[which], 1u, __ATOMIC_RELAXED) == 2000u) {
		xsdk_log_write("gow: particles' %s check: 2000 calls alike: native from now on", name[which]);
	}
}

/* the arithmetic of the original, a float at a time. regs: the register file's floats (64 of 4), copied from regs_at */
#define PART_REGS 64u
void gow_particle_random_ref(float (*regs)[4], float state[4], uint32_t desc)
{
	uint32_t p = 1;
	for (uint32_t i = 0; i < 16u; ++i) {
		int32_t d = (int16_t)RD16(desc + 0x30u + 2u * i);
		if (d < 0)
			continue;
		float v[4];
		for (int k = 0; k < 4; ++k) {
			v[k] = regs[p][k] + state[k] * regs[p + 1u][k];
			int32_t n = (int32_t)(0.5f + state[k] * 65536.0f) * 75;
			state[k] = (float)(n % 65537) * (1.0f / 65536.0f);
		}
		if (i < 8u)
			memcpy(regs[d], v, sizeof v);
		else
			regs[d][3] = v[3];
		p += 2u;
	}
}
uint32_t gow_particle_eval_ref(float out[][4], uint32_t desc, uint32_t regs, uint32_t i, uint32_t end, const float t[4])
{
	uint32_t n = 0;
	for (; i < end; ++i) {
		int32_t kind = (int16_t)RD16(desc + 0x70u + 2u * i);
		if (kind < 0)
			continue;
		uint32_t src = regs + 16u * (uint32_t)(int32_t)(int16_t)RD16(desc + 0x80u + 2u * i);
		for (uint32_t k = 0; k < 4u; ++k) {
			float a = part_f(src + 4u * k), b = part_f(src + 16u + 4u * k), c = part_f(src + 32u + 4u * k),
				d = part_f(src + 48u + 4u * k);
			switch (kind) {
			case 0: out[n][k] = a; break;
			case 1: out[n][k] = (a - b) * t[2]; out[n + 1u][k] = a; break;
			case 2: case 3: out[n][k] = a + b * t[0]; break;
			case 4: case 5: out[n][k] = (a + b * t[0]) + c * t[1]; break;
			case 11: out[n][k] = a + b * t[2]; out[n + 1u][k] = a + b * t[0]; break;
			case 12: out[n][k] = (a + b * t[2]) + c * t[3]; out[n + 1u][k] = (a + b * t[0]) + c * t[1]; break;
			case 16: out[n][k] = a * b; break;
			case 17: out[n][k] = a * (b + c * t[0]); break;
			case 18: out[n][k] = a * ((b + c * t[0]) + d * t[1]); break;
			default: break;
			}
		}
		n += kind == 1 || kind == 11 || kind == 12 ? 2u : kind <= 5 || (kind >= 16 && kind <= 18) ? 1u : 0u;
	}
	return n;
}

#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
static const __vector unsigned char k_part_swap = {3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
static const __vector float k_part_negz = {-0.f, -0.f, -0.f, -0.f};
/* 16 bytes at a guest address of any word alignment (the game's stack isn't 16-byte aligned there) */
static inline __vector float part_ld(uint32_t a)
{
	const unsigned char *p = (const unsigned char *)G(a);
	__vector unsigned char v = vec_perm(vec_ld(0, p), vec_ld(15, p), vec_lvsl(0, p));
	return (__vector float)vec_perm(v, v, k_part_swap);
}
static inline __vector unsigned int part_turn(uint32_t a, __vector float v)
{
	__vector unsigned char s = vec_perm((__vector unsigned char)v, (__vector unsigned char)v, k_part_swap);
	return (__vector unsigned int)vec_perm(s, s, vec_lvsr(0, (const unsigned char *)G(a)));
}
static inline void part_st(uint32_t a, __vector float v)
{
	__vector unsigned int s = part_turn(a, v);
	unsigned int *p = (unsigned int *)G(a);
	vec_ste(s, 0, p);
	vec_ste(s, 4, p);
	vec_ste(s, 8, p);
	vec_ste(s, 12, p);
}
/* a block of guest memory that can be used through one pointer each 16 bytes: no 16 MiB slice's edge in it */
static inline bool part_ok(uint32_t a, uint32_t size)
{
	return !(a & 3u) && (a & 0xffffffu) >= 16u && (a & 0xffffffu) + size <= 0xfffff0u;
}
#endif

int gow_particle_random(uint32_t regs, uint32_t params, uint32_t state, uint32_t desc)
{
#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
	if (g_part_bad || params != regs + 16u || !part_ok(regs, 16u * PART_REGS) || !part_ok(state, 16u))
		return 0;
	const __vector float c65536 = {65536.f, 65536.f, 65536.f, 65536.f}, half = {.5f, .5f, .5f, .5f};
	const __vector float c75 = {75.f, 75.f, 75.f, 75.f}, c65537 = {65537.f, 65537.f, 65537.f, 65537.f};
	const __vector float inv = {1.f / 65537.f, 1.f / 65537.f, 1.f / 65537.f, 1.f / 65537.f};
	const __vector float down = {1.f / 65536.f, 1.f / 65536.f, 1.f / 65536.f, 1.f / 65536.f};
	const __vector float zero = (__vector float)vec_splat_u32(0);
	__vector float x = part_ld(state);
	__vector float n = vec_trunc(vec_madd(x, c65536, half));
	if (!vec_all_le(vec_abs(n), c65536)) /* (a first state out of 0 to 1: the original) */
		return 0;
	int32_t d[16];
	uint32_t used = 0;
	for (uint32_t i = 0; i < 16u; ++i) {
		d[i] = (int16_t)RD16(desc + 0x30u + 2u * i);
		if (d[i] >= (int32_t)PART_REGS)
			return 0;
		used += d[i] >= 0;
	}
	if (!used)
		return 1;
	bool check = __atomic_load_n(&g_part_checks[0], __ATOMIC_RELAXED) < 2000u;
	if (check && !gow_guest_range_valid(regs, 16u * PART_REGS))
		return 0;
	float want[PART_REGS][4], ws[4];
	if (check) {
		for (uint32_t k = 0; k < 4u * PART_REGS; ++k)
			want[k / 4u][k % 4u] = part_f(regs + 4u * k);
		for (uint32_t k = 0; k < 4u; ++k)
			ws[k] = part_f(state + 4u * k);
		gow_particle_random_ref(want, ws, desc);
	}
	uint32_t p = params;
	for (uint32_t i = 0; i < 16u; ++i) {
		if (d[i] < 0)
			continue;
		__vector float v = vec_add(part_ld(p), vec_madd(x, part_ld(p + 16u), k_part_negz));
		uint32_t to = regs + 16u * (uint32_t)d[i];
		if (i < 8u)
			part_st(to, v);
		else
			vec_ste(part_turn(to, v), 12, (unsigned int *)G(to));
		p += 32u;
		__vector float m = vec_madd(n, c75, k_part_negz);
		n = vec_add(vec_nmsub(vec_trunc(vec_madd(m, inv, k_part_negz)), c65537, m), zero);
		x = vec_madd(n, down, zero);
	}
	part_st(state, x);
	if (check) {
		uint32_t bad = 0;
		for (uint32_t k = 0; k < 4u * PART_REGS; ++k)
			if (!part_same(regs + 4u * k, want[k / 4u][k % 4u])) {
				uint32_t b;
				memcpy(&b, &want[k / 4u][k % 4u], 4);
				if (!bad++)
					xsdk_log_write("gow: particles' random values check: word %u: %08X, the original %08X", (unsigned)k,
						(unsigned)RD32(regs + 4u * k), (unsigned)b);
				WR32(regs + 4u * k, b);
			}
		for (uint32_t k = 0; k < 4u; ++k)
			if (!part_same(state + 4u * k, ws[k])) {
				uint32_t b;
				memcpy(&b, &ws[k], 4);
				++bad;
				WR32(state + 4u * k, b);
			}
		part_checked(0, bad);
	}
	return 1;
#else
	float r[PART_REGS][4], x[4]; /* (the PC tests: the reference, through the same hook) */
	(void)params;
	for (uint32_t k = 0; k < 4u * PART_REGS; ++k)
		r[k / 4u][k % 4u] = part_f(regs + 4u * k);
	for (uint32_t k = 0; k < 4u; ++k)
		x[k] = part_f(state + 4u * k);
	gow_particle_random_ref(r, x, desc);
	for (uint32_t k = 0; k < 4u * (PART_REGS + 1u); ++k) {
		uint32_t b;
		memcpy(&b, k < 4u * PART_REGS ? &r[k / 4u][k % 4u] : &x[k % 4u], 4);
		WR32(k < 4u * PART_REGS ? regs + 4u * k : state + 4u * (k % 4u), b);
	}
	return 1;
#endif
}

/* from slot i: the next slot to do (8: all done), and the outputs written << 8. t: the age, half its square, and both
 * for the previous frame */
uint32_t gow_particle_eval(uint32_t slots, uint32_t regs, uint32_t out, uint32_t i, float t0, float t1, float t2, float t3)
{
#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
	uint32_t first = i, n = 0;
	if (g_part_bad || i >= 8u || !part_ok(regs, 16u * (PART_REGS + 3u)) || !part_ok(out, 16u * 16u))
		return i;
	const uint32_t desc = slots - 2u * i; /* (slots: the descriptor + 2 a slot, as the loop steps it) */
	/* (bit k: kind k is done here; 6, 7, 9, 10, 13 and 14 give nothing) */
	const uint32_t known = 1u << 0 | 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6 | 1u << 7 | 1u << 9 | 1u << 10 |
		1u << 11 | 1u << 12 | 1u << 13 | 1u << 14 | 1u << 16 | 1u << 17 | 1u << 18;
	int32_t kind[8], from[8];
	uint32_t end = 8u;
	for (uint32_t s = i; s < 8u; ++s) {
		kind[s] = (int16_t)RD16(desc + 0x70u + 2u * s);
		if (kind[s] < 0)
			continue;
		from[s] = (int16_t)RD16(desc + 0x80u + 2u * s);
		if (kind[s] > 18 || !(known >> kind[s] & 1u) || from[s] < 0 || from[s] >= (int32_t)PART_REGS) {
			end = s;
			break;
		}
	}
	if (end == i)
		return i;
	union { __vector float v; float f[4]; } T = {.f = {t0, t1, t2, t3}};
	const __vector float a0 = vec_splat(T.v, 0), h0 = vec_splat(T.v, 1), a1 = vec_splat(T.v, 2), h1 = vec_splat(T.v, 3);
#define PMUL(x, y) vec_madd(x, y, k_part_negz)
	for (; i < end; ++i) {
		if (kind[i] < 0)
			continue;
		uint32_t src = regs + 16u * (uint32_t)from[i], to = out + 16u * n;
		__vector float a, b, c;
		switch (kind[i]) {
		case 0:
			part_st(to, part_ld(src));
			n += 1u;
			break;
		case 1:
			a = part_ld(src);
			part_st(to, PMUL(vec_sub(a, part_ld(src + 16u)), a1));
			part_st(to + 16u, a);
			n += 2u;
			break;
		case 2:
		case 3:
			part_st(to, vec_add(part_ld(src), PMUL(part_ld(src + 16u), a0)));
			n += 1u;
			break;
		case 4:
		case 5:
			part_st(to, vec_add(vec_add(part_ld(src), PMUL(part_ld(src + 16u), a0)), PMUL(part_ld(src + 32u), h0)));
			n += 1u;
			break;
		case 11:
			a = part_ld(src), b = part_ld(src + 16u);
			part_st(to, vec_add(a, PMUL(b, a1)));
			part_st(to + 16u, vec_add(a, PMUL(b, a0)));
			n += 2u;
			break;
		case 12:
			a = part_ld(src), b = part_ld(src + 16u), c = part_ld(src + 32u);
			part_st(to, vec_add(vec_add(a, PMUL(b, a1)), PMUL(c, h1)));
			part_st(to + 16u, vec_add(vec_add(a, PMUL(b, a0)), PMUL(c, h0)));
			n += 2u;
			break;
		case 16:
			part_st(to, PMUL(part_ld(src), part_ld(src + 16u)));
			n += 1u;
			break;
		case 17:
			part_st(to, PMUL(part_ld(src), vec_add(part_ld(src + 16u), PMUL(part_ld(src + 32u), a0))));
			n += 1u;
			break;
		case 18:
			b = vec_add(vec_add(part_ld(src + 16u), PMUL(part_ld(src + 32u), a0)), PMUL(part_ld(src + 48u), h0));
			part_st(to, PMUL(part_ld(src), b));
			n += 1u;
			break;
		default:
			break;
		}
	}
#undef PMUL
	if (__atomic_load_n(&g_part_checks[1], __ATOMIC_RELAXED) < 2000u) {
		float want[16][4];
		uint32_t bad = gow_particle_eval_ref(want, desc, regs, first, end, T.f) != n;
		for (uint32_t k = 0; k < 4u * n; ++k)
			if (!part_same(out + 4u * k, want[k / 4u][k % 4u])) {
				uint32_t b;
				memcpy(&b, &want[k / 4u][k % 4u], 4);
				if (!bad++)
					xsdk_log_write("gow: particles' motion check: word %u: %08X, the original %08X", (unsigned)k,
						(unsigned)RD32(out + 4u * k), (unsigned)b);
				WR32(out + 4u * k, b);
			}
		part_checked(1, bad);
	}
	return i | n << 8;
#else
	const float t[4] = {t0, t1, t2, t3};
	const uint32_t desc = slots - 2u * i;
	uint32_t end = i, n;
	float o[17][4];
	for (; end < 8u; ++end) {
		int32_t kind = (int16_t)RD16(desc + 0x70u + 2u * end);
		if (kind == 8 || kind == 15 || kind > 18)
			break;
	}
	n = gow_particle_eval_ref(o, desc, regs, i, end, t);
	for (uint32_t k = 0; k < 4u * n; ++k) {
		uint32_t b;
		memcpy(&b, &o[k / 4u][k % 4u], 4);
		WR32(out + 4u * k, b);
	}
	return end | n << 8;
#endif
}

/* ---- the C library's sine and cosine (fn_82025498: sin(x + q * 90 degrees)), native ----
 * Every sprite turned asks for both, and so does the games' other code. The original takes the angle apart in halves
 * of its bits, in memory. The same operations here in the same order, so the same results to the last bit (every float
 * up to 2607.5, sine and cosine, compared with the recompiled original on the PC); others are left to it. */
float gow_sin_quarter(float x, uint32_t q)
{
	double s = (double)(x * 0x1.45f3060000000p-1f);
	double a = __builtin_fabs(s + (s >= 0.0 ? 0.5 : -0.5));
	a = (double)(float)a; /* (the sum is a float's) */
	volatile const double big = 4503599627370496.0;
	double b = big, r = (a + b) - b;
	if (r > a)
		r -= 1.0;
	float y = x;
	if (r != 0.0) {
		float n = (float)(s >= 0.0 ? r : -r) * 0.000061035156250f; /* (2^-14) */
		y = y - n * 0x1.9200000000000p+14f;
		y = y - n * 0x1.fb40000000000p+2f;
		y = y - n * 0x1.4440000000000p-10f;
		y = y - n * 0x1.6800000000000p-25f;
		y = y - n * 0x1.8460000000000p-34f;
		q += (uint32_t)(s >= 0.0 ? (int32_t)r : -(int32_t)r);
	}
	if (-0.000244140625f < y && y < 0.000244140625f) {
		if (q & 1u)
			y = 1.0f;
	} else {
		float z = y * y;
		if (q & 1u)
			y = 1.0f + z * ((-0x1.6493260000000p-10f * z + 0x1.55406c0000000p-5f) * z + -0x1.ffffbe0000000p-2f);
		else
			y = y + (z * y) * ((-0x1.9918dc0000000p-13f * z + 0x1.1106840000000p-7f) * z + -0x1.5555420000000p-3f);
	}
	return q & 2u ? -y : y;
}
#if defined(__PPC__) || defined(__powerpc__)
/* how much the float groups (tools/float_groups.py) save on this machine: eight floats read and written back, each by
 * itself and as two groups, in clocks a float (logged once; under 0.1 ms) */
static void float_group_times(void)
{
	static uint32_t data[8] __attribute__((aligned(128)));
	typedef union { uint32_t w[8]; float f[8]; } Group;
	uint64_t best[2] = {~0ull, ~0ull};
	for (unsigned round = 0; round < 10u; ++round) {
		const unsigned grouped = round & 1u;
		uint64_t t = __builtin_ppc_get_timebase();
		for (unsigned n = 0; n < 50u; ++n) {
			Group g;
			if (grouped) {
				float f[8];
				for (unsigned i = 0; i < 8u; ++i)
					g.w[i] = __builtin_bswap32(((volatile uint32_t *)data)[i]);
				__asm__("" : "+m"(g));
				for (unsigned i = 0; i < 8u; ++i)
					f[i] = g.f[i] + 1.0f;
				for (unsigned i = 0; i < 8u; ++i)
					g.f[i] = f[i];
				__asm__("" : "+m"(g));
				for (unsigned i = 0; i < 8u; ++i)
					((volatile uint32_t *)data)[i] = __builtin_bswap32(g.w[i]);
			} else {
				for (unsigned i = 0; i < 8u; ++i) {
					g.w[0] = __builtin_bswap32(((volatile uint32_t *)data)[i]);
					__asm__("" : "+m"(g));
					g.f[0] = g.f[0] + 1.0f;
					__asm__("" : "+m"(g));
					((volatile uint32_t *)data)[i] = __builtin_bswap32(g.w[0]);
				}
			}
		}
		t = __builtin_ppc_get_timebase() - t;
		if (t < best[grouped])
			best[grouped] = t;
	}
	/* (3.2 GHz over the timebase's 49.875 MHz; 400 floats a round) */
	xsdk_log_write("gow: float groups: a float read and written takes %.1f clocks by itself, %.1f in a group of 8",
		(double)best[0] * 64.16 / 400.0, (double)best[1] * 64.16 / 400.0);
}
#endif
int gow_sin(Cpu *c)
{
#if defined(__PPC__) || defined(__powerpc__)
	static uint32_t timed;
	if (__builtin_expect(!timed, 0) && !__atomic_exchange_n(&timed, 1u, __ATOMIC_RELAXED))
		float_group_times();
#endif
	enum { S0 = __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__ };
	float x = c->vfp.f[S0];
	if (!(x > -2607.5f && x < 2607.5f) || x == 0.0f)
		return 0;
	c->vfp.f[S0] = gow_sin_quarter(x, c->r[0]);
	return 1;
}

/* ---- the shadow builders' vertex transform loops, native (tools/recomp_hooks.py loop_hooks) ----
 * Each iteration: v = the 4 floats at r1; q = c0 * v.x, then q += c1 * v.y, c2 * v.z, c3 * v.w (NEON vmul / vmla:
 * each product rounded, then each sum; denormals flushed); q stored at the stack slot stk and copied to lr; r1 and lr
 * step 16, r7 one, until r7 >= n (signed). The columns come as the NEON d registers' bits (lane 0 in the low word).
 * Out: the registers as the loop leaves them (d0 = the slot's upper half as reloaded, d1 = the last vertex's z and w).
 * The first 300 loops are checked against the same arithmetic done a float at a time. */
typedef struct { uint32_t r1, lr, r7; uint64_t d0, d1, a0, a1; } GowXform;
static float xf_fz(float x)
{
	uint32_t b;
	memcpy(&b, &x, 4);
	if (!(b & 0x7f800000u))
		b &= 0x80000000u;
	else if ((b & 0x7f800000u) == 0x7f800000u && (b & 0x7fffffu))
		b = 0x7fc00000u;
	memcpy(&x, &b, 4);
	return x;
}
static float xf_lane(uint64_t lo, uint64_t hi, unsigned k)
{
	uint32_t u = (uint32_t)((k < 2u ? lo : hi) >> (32u * (k & 1u)));
	float f;
	memcpy(&f, &u, 4);
	return f;
}
static uint32_t g_xform_checks, g_xform_bad;

int gow_xform_loop(GowXform *o, uint32_t r1, uint32_t lr, uint32_t r7, uint32_t n, uint32_t stk, uint64_t c0,
	uint64_t c1, uint64_t c2, uint64_t c3, uint64_t c4, uint64_t c5, uint64_t c6, uint64_t c7)
{
#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
	if (g_xform_bad || ((r1 | lr) & 3u) || (int32_t)(n - r7) <= 0 || n - r7 > 65536u)
		return 0;
	uint32_t iters = n - r7;
	if (!gow_guest_range_valid(r1, iters * 16u) || !gow_guest_range_valid(lr, iters * 16u) ||
		!gow_guest_range_valid(stk, 16u))
		return 0;
	const uint64_t cl[8] = {c0, c1, c2, c3, c4, c5, c6, c7};
	union { __vector float v; uint32_t u[4]; } C[4];
	for (int j = 0; j < 4; ++j) {
		C[j].u[0] = (uint32_t)cl[2 * j];
		C[j].u[1] = (uint32_t)(cl[2 * j] >> 32);
		C[j].u[2] = (uint32_t)cl[2 * j + 1];
		C[j].u[3] = (uint32_t)(cl[2 * j + 1] >> 32);
	}
	const __vector unsigned char sw = {3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
	const __vector float negz = {-0.f, -0.f, -0.f, -0.f};
	const unsigned char *src = (const unsigned char *)G(r1);
	unsigned char *dst = (unsigned char *)G(lr);
	const __vector unsigned char sp = vec_perm(vec_lvsl(0, src), vec_lvsl(0, src), sw);
	bool aligned = !((uintptr_t)dst & 15u);
	union { __vector float v; uint32_t u[4]; } q = {negz}, last = {negz};
	for (uint32_t i = 0; i < iters; ++i) {
		const unsigned char *s = src + 16u * i;
		__builtin_prefetch(s + 256);
		__vector float v = (__vector float)vec_perm(vec_ld(0, s), vec_ld(15, s), sp);
		__vector float a = vec_madd(C[0].v, vec_splat(v, 0), negz);
		a = vec_add(a, vec_madd(C[1].v, vec_splat(v, 1), negz));
		a = vec_add(a, vec_madd(C[2].v, vec_splat(v, 2), negz));
		a = vec_add(a, vec_madd(C[3].v, vec_splat(v, 3), negz));
		if (aligned) {
			vec_st(vec_perm((__vector unsigned char)a, (__vector unsigned char)a, sw), 0, dst + 16u * i);
		} else {
			q.v = a;
			for (int k = 0; k < 4; ++k)
				WR32(lr + 16u * i + 4u * k, q.u[k]);
		}
		if (i + 1u == iters) {
			q.v = a;
			last.v = v;
		}
	}
	if (g_xform_checks < 300u) {
		/* the same arithmetic a float at a time, as the recompiled loop does it */
		uint32_t bad = 0;
		for (uint32_t i = 0; i < iters; ++i) {
			float x[4];
			for (int k = 0; k < 4; ++k) {
				uint32_t b = RD32(r1 + 16u * i + 4u * k);
				memcpy(&x[k], &b, 4);
				x[k] = xf_fz(x[k]);
			}
			for (unsigned l = 0; l < 4u; ++l) {
				float a = xf_fz(xf_fz(xf_lane(cl[0], cl[1], l)) * x[0]);
				for (unsigned j = 1; j < 4u; ++j)
					a = xf_fz(xf_fz(a) + xf_fz(xf_fz(xf_lane(cl[2 * j], cl[2 * j + 1], l)) * x[j]));
				uint32_t want;
				memcpy(&want, &a, 4);
				uint32_t at = lr + 16u * i + 4u * l;
				if (RD32(at) != want) {
					if (!bad++)
						xsdk_log_write("gow: shadow transform check: vertex %u lane %u: %08X, the original %08X",
							(unsigned)i, l, (unsigned)RD32(at), (unsigned)want);
					WR32(at, want);
				}
				if (i + 1u == iters)
					q.u[l] = want;
			}
		}
		if (bad) {
			__atomic_store_n(&g_xform_bad, 1u, __ATOMIC_RELAXED);
			xsdk_log_write("gow: shadow transform check: %u words differ: the original from now on", (unsigned)bad);
		} else if (__atomic_add_fetch(&g_xform_checks, 1u, __ATOMIC_RELAXED) == 300u) {
			xsdk_log_write("gow: shadow transform check: 300 loops alike: native from now on");
		}
	}
	for (int k = 0; k < 4; ++k)
		WR32(stk + 4u * k, q.u[k]);
	o->r1 = r1 + 16u * iters;
	o->lr = lr + 16u * iters;
	o->r7 = n;
	o->a0 = (uint64_t)q.u[0] | (uint64_t)q.u[1] << 32;
	o->a1 = (uint64_t)q.u[2] | (uint64_t)q.u[3] << 32;
	o->d0 = o->a1;
	o->d1 = (uint64_t)last.u[2] | (uint64_t)last.u[3] << 32; /* (the bits as loaded: RD32N's) */
	return 1;
#else
	(void)o, (void)r1, (void)lr, (void)r7, (void)n, (void)stk, (void)c0, (void)c1, (void)c2, (void)c3, (void)c4, (void)c5,
		(void)c6, (void)c7;
	return 0;
#endif
}
