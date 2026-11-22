#include "memory_selftest.h"

#include <string.h>

#include "guest_memory.h"
#include "../runtime/recompiler/nativ/rt.h"
#if defined(GOW_STAGE2_REAL)
#include "../runtime/recompiler/nativ/gow_extracted.h"
#endif
#include "xsdk/log.h"

static unsigned g_pass, g_total;

static bool check(bool ok, const char *name, uint32_t got, uint32_t want)
{
	g_total++;
	g_pass += ok;
	xsdk_log_write("gow: mem selftest %s %-34s got=0x%08X want=0x%08X", ok ? "PASS" : "FAIL", name,
		(unsigned)got, (unsigned)want);
	return ok;
}

static uint8_t host_byte(uint32_t a)
{
	uint8_t b = 0;
	gow_guest_read(&b, a, 1);
	return b;
}

static uint32_t host_le32(uint32_t a)
{
	return (uint32_t)host_byte(a) | (uint32_t)host_byte(a + 1) << 8 | (uint32_t)host_byte(a + 2) << 16 |
		(uint32_t)host_byte(a + 3) << 24;
}

static void synthetic(uint32_t buf)
{
	/* layout: guest memory is little-endian whatever the host */
	WR32(buf, 0x11223344u);
	check(host_byte(buf) == 0x44 && host_byte(buf + 3) == 0x11, "WR32 stores little-endian", host_le32(buf),
		0x11223344u);
	check(RD32(buf) == 0x11223344u, "RD32 aligned", RD32(buf), 0x11223344u);
	WR16(buf + 8, 0xBEEF);
	check(host_byte(buf + 8) == 0xEF && RD16(buf + 8) == 0xBEEF, "WR16/RD16", RD16(buf + 8), 0xBEEF);
	WR8(buf + 10, 0x5A);
	check(RD8(buf + 10) == 0x5A, "WR8/RD8", RD8(buf + 10), 0x5A);
	WR64(buf + 16, 0x0123456789ABCDEFull);
	check(RD32(buf + 16) == 0x89ABCDEFu && RD32(buf + 20) == 0x01234567u && RD64(buf + 16) == 0x0123456789ABCDEFull,
		"WR64/RD64 (low word first)", RD32(buf + 16), 0x89ABCDEFu);

	/* misaligned accesses take the byte path */
	WR32(buf + 33, 0xCAFEBABEu);
	check(RD32(buf + 33) == 0xCAFEBABEu && host_byte(buf + 33) == 0xBE, "RD32/WR32 misaligned", RD32(buf + 33),
		0xCAFEBABEu);
	WR16(buf + 41, 0x1234);
	check(RD16(buf + 41) == 0x1234, "RD16/WR16 misaligned", RD16(buf + 41), 0x1234);

	/* ordered / volatile loads agree with plain ones */
	check(RD32A(buf) == 0x11223344u && RD32V(buf) == 0x11223344u && RD32A(buf + 33) == 0xCAFEBABEu,
		"RD32A/RD32V", RD32A(buf), 0x11223344u);
	check(RD16A(buf + 8) == 0xBEEF && RD16V(buf + 8) == 0xBEEF, "RD16A/RD16V", RD16A(buf + 8), 0xBEEF);

	/* exclusives (the values must not come back byte-swapped) */
	WR32(buf + 48, 41);
	uint32_t old = LDREX(buf + 48);
	uint32_t failed = STREX(buf + 48, old + 1);
	check(old == 41 && failed == 0 && RD32(buf + 48) == 42, "LDREX/STREX", RD32(buf + 48), 42);
	old = LDREX(buf + 48);
	WR32(buf + 48, 100); /* another writer in between: the store must fail */
	failed = STREX(buf + 48, old + 1);
	check(failed == 1 && RD32(buf + 48) == 100, "STREX fails after a change", RD32(buf + 48), 100);
	WR64(buf + 56, 0x00000001FFFFFFFFull);
	uint64_t old64 = LDREXD(buf + 56);
	failed = STREXD(buf + 56, old64 + 1);
	check(failed == 0 && RD64(buf + 56) == 0x0000000200000000ull, "LDREXD/STREXD", RD32(buf + 60), 2);
	WR16(buf + 64, 0x0102);
	old = LDREXH(buf + 64);
	failed = STREXH(buf + 64, old + 1);
	check(old == 0x0102 && failed == 0 && RD16(buf + 64) == 0x0103, "LDREXH/STREXH", RD16(buf + 64), 0x0103);

	/* address resolution */
	check(gow_guest_range_valid(buf, 64) && !gow_guest_range_valid(0x20000000u, 4) &&
		!gow_guest_range_valid(0x00001000u, 4), "valid / unmapped ranges", buf, buf);
	check(gow_guest_range_valid(GOW_GUEST_VAR_BASE, 4) &&
		gow_guest_range_valid(GOW_GUEST_VAR_BASE + GOW_GUEST_VAR_SIZE - 4, 4) &&
		!gow_guest_range_valid(GOW_GUEST_VAR_BASE + GOW_GUEST_VAR_SIZE, 4), "variable slots at 0xFFF00000",
		GOW_GUEST_VAR_BASE, GOW_GUEST_VAR_BASE);
	WR32(GOW_GUEST_VAR_BASE + 0x1000, 0xA1B2C3D4u);
	check(RD32(GOW_GUEST_VAR_BASE + 0x1000) == 0xA1B2C3D4u, "RD32/WR32 in the 0xFF slice",
		RD32(GOW_GUEST_VAR_BASE + 0x1000), 0xA1B2C3D4u);

	/* heap */
	uint32_t a = gow_guest_alloc(100, 16), b = gow_guest_alloc(70000, 4096), z = gow_guest_alloc(4096, 64);
	bool zeroed = true;
	for (uint32_t i = 0; i < 4096; i += 4)
		zeroed = zeroed && RD32(z + i) == 0;
	check(a && b && z && (a & 15) == 0 && (b & 4095) == 0 && (z & 63) == 0 && b >= a + 100 && z >= b + 70000 &&
		gow_guest_range_valid(b, 70000) && zeroed, "heap alloc: aligned, disjoint, zeroed", b, b);
}

#if defined(GOW_STAGE2_REAL)
static GuestFn find_fn(uint32_t address)
{
	for (unsigned i = 0; i < gow_extracted_function_count; ++i)
		if (gow_extracted_functions[i].address == address)
			return gow_extracted_functions[i].fn;
	return 0;
}

#define LR_SENTINEL 0xDEADBEEEu

static bool call(uint32_t address, Cpu *c, uint32_t stack_top)
{
	GuestFn fn = find_fn(address);
	if (!fn) {
		check(false, "function missing from the build", address, address);
		return false;
	}
	c->r[13] = stack_top;
	c->r[14] = LR_SENTINEL;
	c->stop = 0;
	fn(c);
	return c->stop == 0 && c->r[13] == stack_top;
}

static uint32_t fnv1(uint32_t h, const char *s)
{
	for (; *s; ++s)
		h = (h * 16777619u) ^ (uint8_t)*s;
	return h;
}

static void real_functions(uint32_t data, uint32_t stack_top)
{
	Cpu c;
	bool ok;

	/* ldr r0, [r0, #4]; bx lr */
	memset(&c, 0, sizeof c);
	WR32(data + 4, 0x13579BDFu);
	c.r[0] = data;
	ok = call(0x8113dd04u, &c, stack_top) && c.r[0] == 0x13579BDFu;
	check(ok, "gow1 fn_8113dd04 ldr [r0,#4]", c.r[0], 0x13579BDFu);

	/* str r1, [r0, #0x2c]; bx lr */
	memset(&c, 0, sizeof c);
	c.r[0] = data;
	c.r[1] = 0x2468ACE0u;
	ok = call(0x81142ea8u, &c, stack_top) && RD32(data + 0x2c) == 0x2468ACE0u && host_byte(data + 0x2c) == 0xE0;
	check(ok, "gow1 fn_81142ea8 str [r0,#0x2c]", RD32(data + 0x2c), 0x2468ACE0u);

	/* ldr r0, [r0, r1]; bx lr */
	memset(&c, 0, sizeof c);
	WR32(data + 0x40, 0x0BADF00Du);
	c.r[0] = data;
	c.r[1] = 0x40;
	ok = call(0x8118f624u, &c, stack_top) && c.r[0] == 0x0BADF00Du;
	check(ok, "gow1 fn_8118f624 ldr [r0,r1]", c.r[0], 0x0BADF00Du);

	/* ldm r1, {r0, r1}; bx lr */
	memset(&c, 0, sizeof c);
	WR32(data + 0x50, 0x11111111u);
	WR32(data + 0x54, 0x22222222u);
	c.r[1] = data + 0x50;
	ok = call(0x811a8f80u, &c, stack_top) && c.r[0] == 0x11111111u && c.r[1] == 0x22222222u;
	check(ok, "gow1 fn_811a8f80 ldm {r0,r1}", c.r[1], 0x22222222u);

	/* vldr s0, [r0, #4]; bx lr */
	memset(&c, 0, sizeof c);
	float f = 3.25f;
	uint32_t fbits;
	memcpy(&fbits, &f, 4);
	WR32(data + 0x64, fbits);
	c.r[0] = data + 0x60;
	ok = call(0x8115c276u, &c, stack_top) && c.vfp.s[VFP_SI(0)] == fbits && c.vfp.f[VFP_SI(0)] == 3.25f;
	check(ok, "gow1 fn_8115c276 vldr s0 (3.25f)", c.vfp.s[VFP_SI(0)], fbits);

	/* compare-and-swap: ldrex/strex; r0 ptr, r1 new, r2 expected; returns the old value */
	memset(&c, 0, sizeof c);
	WR32(data + 0x80, 7);
	c.r[0] = data + 0x80;
	c.r[1] = 9;
	c.r[2] = 7;
	ok = call(0x81152e8cu, &c, stack_top) && c.r[0] == 7 && RD32(data + 0x80) == 9;
	check(ok, "gow1 fn_81152e8c CAS hit", RD32(data + 0x80), 9);
	memset(&c, 0, sizeof c);
	c.r[0] = data + 0x80;
	c.r[1] = 50;
	c.r[2] = 7;
	ok = call(0x81152e8cu, &c, stack_top) && c.r[0] == 9 && RD32(data + 0x80) == 9;
	check(ok, "gow1 fn_81152e8c CAS miss", RD32(data + 0x80), 9);

	/* atomic fetch-add: returns the old value */
	memset(&c, 0, sizeof c);
	WR32(data + 0x84, 1000);
	c.r[0] = data + 0x84;
	c.r[1] = 234;
	ok = call(0x81152ea2u, &c, stack_top) && c.r[0] == 1000 && RD32(data + 0x84) == 1234;
	check(ok, "gow1 fn_81152ea2 atomic add", RD32(data + 0x84), 1234);

	/* 64-bit atomic add: ldrexd/strexd; r0 ptr, r2:r3 addend; returns the old value in r0:r1 */
	memset(&c, 0, sizeof c);
	WR64(data + 0x88, 0x00000005FFFFFFFFull);
	c.r[0] = data + 0x88;
	c.r[2] = 1;
	c.r[3] = 0;
	ok = call(0x81152eb6u, &c, stack_top) && c.r[0] == 0xFFFFFFFFu && c.r[1] == 5 &&
		RD64(data + 0x88) == 0x0000000600000000ull;
	check(ok, "gow1 fn_81152eb6 atomic add64", RD32(data + 0x8c), 6);

	/* FNV-1 string hash loop (ldrb, writeback); r0 string, r1 initial hash */
	static const char text[] = "GOD OF WAR";
	gow_guest_write(data + 0x100, text, sizeof text);
	memset(&c, 0, sizeof c);
	c.r[0] = data + 0x100;
	c.r[1] = 2166136261u;
	uint32_t want = fnv1(2166136261u, text);
	ok = call(0x81128f2eu, &c, stack_top) && c.r[0] == want;
	check(ok, "gow1 fn_81128f2e FNV-1 hash", c.r[0], want);

	/* stream read: struct +0x18 bytes left, +0x1c cursor; copies min(left, r2) bytes to r1; returns the count */
	uint32_t s = data + 0x200, src = data + 0x240, dst = data + 0x280;
	gow_guest_write(src, "abcdefghij", 10);
	WR32(s + 0x18, 10);
	WR32(s + 0x1c, src);
	memset(&c, 0, sizeof c);
	c.r[0] = s;
	c.r[1] = dst;
	c.r[2] = 6;
	char got[7] = {0};
	ok = call(0x81108382u, &c, stack_top) && c.r[0] == 6 && RD32(s + 0x18) == 4 && RD32(s + 0x1c) == src + 6 &&
		gow_guest_read(got, dst, 6) && memcmp(got, "abcdef", 6) == 0;
	check(ok, "gow1 fn_81108382 stream read", c.r[0], 6);

	/* nested loops zeroing 2 x 5 x 7 words (280 bytes) */
	uint32_t z = data + 0x400;
	for (uint32_t i = 0; i < 300; ++i)
		WR8(z + i, 0xAA);
	memset(&c, 0, sizeof c);
	c.r[0] = z;
	bool cleared = call(0x81117136u, &c, stack_top);
	for (uint32_t i = 0; i < 280; ++i)
		cleared = cleared && RD8(z + i) == 0;
	for (uint32_t i = 280; i < 300; ++i)
		cleared = cleared && RD8(z + i) == 0xAA;
	check(cleared, "gow1 fn_81117136 clear 280 bytes", RD8(z + 279), 0);
}
#endif

bool gow_memory_selftest(void)
{
	g_pass = g_total = 0;
	uint32_t buf = gow_guest_alloc(4096, 64);
	check(buf != 0, "heap gives a test buffer", buf, buf);
	if (buf)
		synthetic(buf);
#if defined(GOW_STAGE2_REAL)
	uint32_t stack = gow_guest_alloc(64u * 1024u, 4096);
	uint32_t data = gow_guest_alloc(4096, 64);
	if (stack && data) {
		xsdk_log_write("gow: mem selftest: %u real GoW 1 functions linked", gow_extracted_function_count);
		real_functions(data, stack + 64u * 1024u);
	} else {
		check(false, "heap gives a stack and data", stack, data);
	}
#else
	xsdk_log_write("gow: mem selftest: no real game functions linked (configure with -DGOW_RECOMP_DIR=...)");
#endif
	gow_guest_memory_log();
	xsdk_log_write("gow: mem selftest result: %u/%u passed", g_pass, g_total);
	return g_pass == g_total;
}
