/* Vita HLE: kernel (SceLibKernel, SceSysmem, SceThreadmgr) and the C library's host-preferred functions. */
#include "vita_runtime.h"

#include <string.h>

#include "../../memory/guest_memory.h"
#include "xsdk/log.h"

/* ---- memory and strings (host-preferred over libc's own: same result, faster) ---- */
static void h_memcpy(Cpu *c)
{
	uint32_t d = A0, s = A1, n = A2;
	void *dp = gow_guest_host_ptr(d, n), *sp = gow_guest_host_ptr(s, n);
	if (n && (!dp || !sp))
		gow_vita_stop("memcpy(0x%08X, 0x%08X, %u) outside guest memory", (unsigned)d, (unsigned)s, (unsigned)n);
	if (n)
		memmove(dp, sp, n);
	RET(d);
}

static void h_memset(Cpu *c)
{
	uint32_t d = A0, n = A2;
	void *dp = gow_guest_host_ptr(d, n);
	if (n && !dp)
		gow_vita_stop("memset(0x%08X, %u) outside guest memory", (unsigned)d, (unsigned)n);
	if (n)
		memset(dp, (int)(A1 & 0xFF), n);
	RET(d);
}

static void h_memcmp(Cpu *c)
{
	uint32_t n = A2;
	const void *a = gow_guest_host_ptr(A0, n), *b = gow_guest_host_ptr(A1, n);
	if (n && (!a || !b))
		gow_vita_stop("memcmp outside guest memory");
	int r = n ? memcmp(a, b, n) : 0;
	RET(r < 0 ? -1 : r > 0);
}

static uint32_t guest_strlen(uint32_t s)
{
	uint32_t n = 0;
	while (RD8(s + n))
		n++;
	return n;
}

static void h_strlen(Cpu *c)
{
	RET(guest_strlen(A0));
}

static void h_strcmp(Cpu *c)
{
	uint32_t a = A0, b = A1;
	for (;; a++, b++) {
		uint8_t x = RD8(a), y = RD8(b);
		if (x != y || !x) {
			RET(x < y ? -1 : x > y);
			return;
		}
	}
}

static void h_strncmp(Cpu *c)
{
	uint32_t a = A0, b = A1, n = A2;
	for (; n; n--, a++, b++) {
		uint8_t x = RD8(a), y = RD8(b);
		if (x != y || !x) {
			RET(x < y ? -1 : x > y);
			return;
		}
	}
	RET(0);
}

static void h_strcpy(Cpu *c)
{
	uint32_t d = A0, s = A1;
	uint8_t ch;
	do {
		ch = RD8(s++);
		WR8(d++, ch);
	} while (ch);
	RET(A0);
}

static void h_strncpy(Cpu *c)
{
	uint32_t d = A0, s = A1, n = A2;
	for (; n && RD8(s); n--)
		WR8(d++, RD8(s++));
	for (; n; n--)
		WR8(d++, 0);
	RET(A0);
}

static void h_strchr(Cpu *c)
{
	uint32_t s = A0;
	uint8_t ch = (uint8_t)A1;
	for (;; s++) {
		uint8_t x = RD8(s);
		if (x == ch) {
			RET(s);
			return;
		}
		if (!x) {
			RET(0);
			return;
		}
	}
}

static void h_strrchr(Cpu *c)
{
	uint32_t s = A0, last = 0;
	uint8_t ch = (uint8_t)A1;
	for (;; s++) {
		uint8_t x = RD8(s);
		if (x == ch)
			last = s;
		if (!x)
			break;
	}
	RET(last);
}

static void h_memchr(Cpu *c)
{
	uint32_t s = A0, n = A2;
	uint8_t ch = (uint8_t)A1;
	for (; n; n--, s++)
		if (RD8(s) == ch) {
			RET(s);
			return;
		}
	RET(0);
}

/* ---- TLS ---- */
/* __tls_get_addr(tls_index *): {module, offset}; every module's TLS is the program's block here */
static void h_tls_get_addr(Cpu *c)
{
	RET(recomp_tpidruro + RD32(A0 + 4));
}

/* ---- process ---- */
static void h_get_process_param(Cpu *c)
{
	RET(gow_vita_process_param());
}

const GowHleEntry gow_hle_kernel[] = {
	{"memcpy", h_memcpy},
	{"memmove", h_memcpy},
	{"sceClibMemcpy", h_memcpy},
	{"sceClibMemmove", h_memcpy},
	{"memset", h_memset},
	{"sceClibMemset", h_memset},
	{"memcmp", h_memcmp},
	{"memchr", h_memchr},
	{"strlen", h_strlen},
	{"strcmp", h_strcmp},
	{"strncmp", h_strncmp},
	{"strcpy", h_strcpy},
	{"strncpy", h_strncpy},
	{"strchr", h_strchr},
	{"strrchr", h_strrchr},
	{"__tls_get_addr", h_tls_get_addr},
	{"sceKernelGetProcessParam", h_get_process_param},
	{0, 0},
};
