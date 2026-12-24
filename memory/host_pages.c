#include "host_pages.h"

#if defined(__PPC__) || defined(__powerpc__)

#include "xsdk/kernel.h"

void *gow_host_reserve(uint32_t size)
{
	void *base = 0;
	uint32_t bytes = size;
	if (!NT_SUCCESS(NtAllocateVirtualMemory(&base, &bytes, MEM_RESERVE, PAGE_READWRITE, 0)))
		return 0;
	return base;
}

void *gow_host_reserve_at(void *address, uint32_t size)
{
	void *base = address;
	uint32_t bytes = size;
	return NT_SUCCESS(NtAllocateVirtualMemory(&base, &bytes, MEM_RESERVE, PAGE_READWRITE, 0)) ? base : 0;
}

bool gow_host_commit(void *address, uint32_t size)
{
	void *base = address;
	uint32_t bytes = size;
	/* Committed pages come back zero-filled. */
	return NT_SUCCESS(NtAllocateVirtualMemory(&base, &bytes, MEM_COMMIT, PAGE_READWRITE, 0)) && base == address;
}

void gow_host_release(void *address, uint32_t size)
{
	(void)size;
	void *base = address;
	uint32_t bytes = 0;
	NtFreeVirtualMemory(&base, &bytes, MEM_RELEASE, 0);
}

/* ---- pages given RAM when first touched ---- */
#include <stdio.h>
#include <string.h>
#include "xsdk/log.h"

enum { GRANULE = 0x10000, MAX_GRANULES = 8192 };
static uint32_t g_lazy_base, g_lazy_size; /* 0: off */
static uint32_t g_resident[MAX_GRANULES / 32];
static uint32_t g_lazy_given;
static volatile uint32_t g_lazy_faults, g_lazy_failed;

bool gow_host_lazy_on(void) { return g_lazy_size != 0; }
uint32_t gow_host_lazy_bytes(void) { return __atomic_load_n(&g_lazy_given, __ATOMIC_RELAXED) * GRANULE; }

static void mark_resident(uint32_t granule)
{
	uint32_t bit = 1u << (granule & 31u);
	if (!(__atomic_fetch_or(&g_resident[granule / 32u], bit, __ATOMIC_ACQ_REL) & bit))
		__atomic_fetch_add(&g_lazy_given, 1u, __ATOMIC_RELAXED);
}

static bool give(uint32_t address) /* (committing a committed page keeps what it holds) */
{
	uint32_t granule = (address - g_lazy_base) / GRANULE;
	void *base = (void *)(uintptr_t)(g_lazy_base + granule * GRANULE);
	uint32_t bytes = GRANULE;
	if (!NT_SUCCESS(NtAllocateVirtualMemory(&base, &bytes, MEM_COMMIT, PAGE_READWRITE, 0)))
		return false;
	mark_resident(granule);
	return true;
}

bool gow_host_resident(const void *address)
{
	uint32_t a = (uint32_t)(uintptr_t)address;
	if (!g_lazy_size || a - g_lazy_base >= g_lazy_size)
		return true;
	uint32_t granule = (a - g_lazy_base) / GRANULE;
	return (__atomic_load_n(&g_resident[granule / 32u], __ATOMIC_ACQUIRE) >> (granule & 31u)) & 1u;
}

bool gow_host_lazy_touch(const void *address, uint32_t size)
{
	uint32_t a = (uint32_t)(uintptr_t)address;
	if (!g_lazy_size || !size || a - g_lazy_base >= g_lazy_size)
		return true;
	for (uint32_t g = a & ~(GRANULE - 1u); g < a + size && g - g_lazy_base < g_lazy_size; g += GRANULE)
		if (!gow_host_resident((void *)(uintptr_t)g) && !give(g))
			return false;
	return true;
}

/* a fault that isn't a first touch ends the title without a word in its log: what it was, where (addr2line on the build's
 * .elf) and the calls that led there. Once: the log itself may be what faulted. */
__attribute__((weak)) const char *gow_hle_thread_name(void);
__attribute__((noinline)) static void report_fault(const uint32_t *record, const uint8_t *context)
{
	static uint32_t reported;
	if (__atomic_fetch_add(&reported, 1u, __ATOMIC_ACQ_REL) != 0u)
		return;
	const uint32_t *w = (const uint32_t *)(const void *)context;
	uint32_t r1 = w[(0x18 + 8 * 1 + 4) / 4];
	xsdk_log_write("gow: CRASH %08X at %08X lr %08X, %s of %08X, thread %s", (unsigned)record[0], (unsigned)w[2], (unsigned)w[3],
		record[4] >= 2u ? (record[5] ? "write" : "read") : "access", (unsigned)record[record[4] >= 2u ? 6 : 5],
		gow_hle_thread_name ? gow_hle_thread_name() : "?");
	for (int i = 0; i < 32; i += 8) {
		const uint32_t *r = w + 0x18 / 4 + 2 * i + 1;
		xsdk_log_write("gow: CRASH r%-2d %08X %08X %08X %08X %08X %08X %08X %08X", i, (unsigned)r[0], (unsigned)r[2], (unsigned)r[4],
			(unsigned)r[6], (unsigned)r[8], (unsigned)r[10], (unsigned)r[12], (unsigned)r[14]);
	}
	for (int i = 0; i < 16 && r1 && !(r1 & 7u); ++i) {
		uint32_t up = *(const uint32_t *)(uintptr_t)r1;
		if (up <= r1 || up - r1 > 0x100000u)
			break;
		xsdk_log_write("gow: CRASH called from %08X", (unsigned)((const uint32_t *)(uintptr_t)up)[1]);
		r1 = up;
	}
}

/* the kernel calls it on the faulting thread with r3 at {record, context} (xsdk docs/HARDWARE.md, "How the kernel hands a
 * title its faults"); the record: code, flags, nested, instruction, parameters, read or write, address. -1 runs the
 * instruction again. No lock, no log, no vector registers: it can come inside anything. */
__attribute__((target("no-altivec"))) static int32_t on_fault(uint32_t pointers)
{
	const uint32_t *record = *(const uint32_t *const *)(uintptr_t)pointers;
	if (record[0] != 0xC0000005u || record[4] < 2u || record[6] - g_lazy_base >= g_lazy_size) {
		report_fault(record, ((const uint8_t *const *)(uintptr_t)pointers)[1]);
		return 0;
	}
	uint32_t granule = (record[6] - g_lazy_base) / GRANULE;
	void *base = (void *)(uintptr_t)(g_lazy_base + granule * GRANULE);
	uint32_t bytes = GRANULE;
	if (!NT_SUCCESS(NtAllocateVirtualMemory(&base, &bytes, MEM_COMMIT, PAGE_READWRITE, 0))) {
		g_lazy_failed++;
		report_fault(record, ((const uint8_t *const *)(uintptr_t)pointers)[1]);
		return 0;
	}
	uint32_t bit = 1u << (granule & 31u);
	if (!(__atomic_fetch_or(&g_resident[granule / 32u], bit, __ATOMIC_ACQ_REL) & bit))
		__atomic_fetch_add(&g_lazy_given, 1u, __ATOMIC_RELAXED);
	g_lazy_faults++;
	return -1;
}

/* a first store and a first load into two reserved granules, with registers of every kind loaded before and looked at
 * after: what the handler's caller doesn't put back would break the recompiled code in ways no log shows */
static bool resumes_whole(uint32_t page)
{
	static uint32_t in[4] __attribute__((aligned(16))) = {0x3F9D70A4u, 0x40490FDBu, 0xC0DE1234u, 0x12345678u};
	static uint32_t out[40] __attribute__((aligned(16)));
	memset(out, 0, sizeof out);
	for (int load = 0; load < 2; ++load) {
		uint32_t cr_before = 0, cr_after = 1, ctr = 0, r10 = 0, r11 = 0, r12 = 0;
		__asm__ volatile(
			"lvx 0,0,%[in]\n lvx 5,0,%[in]\n lvx 13,0,%[in]\n lvx 20,0,%[in]\n lvx 31,0,%[in]\n"
			"lfd 0,0(%[in])\n lfd 5,0(%[in])\n lfd 13,0(%[in])\n"
			"lis 10,0x1357\n ori 10,10,0x2468\n mtctr 10\n li 11,77\n li 12,-5\n"
			"cmpwi 1,11,0\n cmpwi 6,12,0\n mfcr %[crb]\n"
			"cmpwi 7,%[load],0\n bne 7,1f\n stw 11,0(%[page])\n b 2f\n1: lwz 9,0(%[page])\n2:\n"
			"mfcr %[cra]\n mfctr %[ctr]\n mr %[r10],10\n mr %[r11],11\n mr %[r12],12\n"
			"stvx 0,0,%[out]\n li 9,16\n stvx 5,9,%[out]\n li 9,32\n stvx 13,9,%[out]\n li 9,48\n stvx 20,9,%[out]\n"
			"li 9,64\n stvx 31,9,%[out]\n stfd 0,80(%[out])\n stfd 5,88(%[out])\n stfd 13,96(%[out])\n"
			: [crb] "=&r"(cr_before), [cra] "=&r"(cr_after), [ctr] "=&r"(ctr), [r10] "=&r"(r10), [r11] "=&r"(r11), [r12] "=&r"(r12)
			: [in] "b"(in), [out] "b"(out), [page] "b"(page + (load ? GRANULE : 0)), [load] "r"(load)
			: "r9", "r10", "r11", "r12", "ctr", "cr0", "cr1", "cr6", "cr7", "fr0", "fr5", "fr13", "v0", "v5", "v13", "v20", "v31",
			  "memory");
		bool ok = ((cr_before ^ cr_after) & 0x0F0000F0u) == 0 && ctr == 0x13572468u && r10 == 0x13572468u && r11 == 77u &&
			(int32_t)r12 == -5;
		for (int v = 0; v < 5; ++v)
			ok = ok && !memcmp(&out[4 * v], in, 16);
		for (int f = 0; f < 3; ++f)
			ok = ok && !memcmp(&out[20 + 2 * f], in, 8);
		if (!ok) {
			xsdk_log_write("gow: lazy memory: registers changed across a fault (%s): cr %08X/%08X ctr %08X r10 %08X r11 %08X r12 %08X "
				"v0 %08X v5 %08X v13 %08X v20 %08X v31 %08X f0 %08X", load ? "load" : "store", (unsigned)cr_before, (unsigned)cr_after,
				(unsigned)ctr, (unsigned)r10, (unsigned)r11, (unsigned)r12, (unsigned)out[0], (unsigned)out[4], (unsigned)out[8],
				(unsigned)out[12], (unsigned)out[16], (unsigned)out[20]);
			return false;
		}
	}
	return *(volatile uint32_t *)(uintptr_t)page == 77u && *(volatile uint32_t *)(uintptr_t)(page + GRANULE) == 0u;
}

bool gow_host_lazy_start(void *base, uint32_t size)
{
	static const char *const marker = "lazy_memory.try";
	if (g_lazy_size || size < 4u * GRANULE || size / GRANULE > MAX_GRANULES)
		return g_lazy_size != 0;
	FILE *f = fopen("no_lazy_memory.txt", "rb");
	if (f) {
		fclose(f);
		xsdk_log_write("gow: lazy memory off (no_lazy_memory.txt)");
		return false;
	}
	MM_QUERY_STATISTICS_RESULT st;
	memset(&st, 0, sizeof st);
	st.size = sizeof st;
	if (!NT_SUCCESS(MmQueryStatistics(&st)) || (st.title.image_pages >> 8) < 16u) {
		/* its test is run all the same, over pages with RAM: no fault, but whether the test itself holds */
		uint8_t *end = (uint8_t *)base + size - 2u * GRANULE;
		bool ok = gow_host_commit(end, 2u * GRANULE) && resumes_whole((uint32_t)(uintptr_t)end);
		*(volatile uint32_t *)end = 0;
		xsdk_log_write("gow: lazy memory off (an emulator, by its memory figures); its test without faults: %s", ok ? "good" : "BAD");
		return false;
	}
	/* (23 December, issue #4: a console left with the marker from one start cut short ran every start after it with
	 * the heap's RAM given up front, too little of it: "guest heap full" and the game never began) a marker of one
	 * failed start: the test once more; of two in a row: off until it is deleted */
	int tries = 0;
	if ((f = fopen(marker, "rb")) != 0) {
		char b[16] = {0};
		size_t got = fread(b, 1, sizeof b - 1u, f);
		fclose(f);
		tries = got && strstr(b, "again") ? 2 : 1;
		if (tries >= 2) {
			xsdk_log_write("gow: lazy memory off: two starts in a row ended inside its test (delete %s to try again)", marker);
			return false;
		}
		xsdk_log_write("gow: lazy memory: the last start ended inside its test; tried once more");
	}
	HANDLE kernel = 0;
	uint32_t (*set)(uint32_t, uint32_t) = 0;
	void *proc = 0;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || !NT_SUCCESS(XexGetProcedureAddress(kernel, 0x36D, &proc)) || !proc) {
		xsdk_log_write("gow: lazy memory off: the kernel has no RtlSetVectoredExceptionHandler");
		return false;
	}
	set = (uint32_t (*)(uint32_t, uint32_t))(uintptr_t)proc;
	f = fopen(marker, "wb");
	if (!f) {
		xsdk_log_write("gow: lazy memory off: %s can't be written", marker);
		return false;
	}
	fputs(tries ? "testing again\n" : "testing\n", f);
	fclose(f);
	g_lazy_base = (uint32_t)(uintptr_t)base;
	g_lazy_size = size;
	uint32_t r = set((uint32_t)(uintptr_t)on_fault, (uint32_t)(uintptr_t)on_fault);
	bool ok = resumes_whole(g_lazy_base + size - 2u * GRANULE); /* the heap's last granules: the last to be allocated */
	remove(marker);
	xsdk_log_write("gow: lazy memory %s (handler set: %u, faults taken %u)", ok ? "ON: pages get RAM when first touched" : "off: its test failed",
		(unsigned)r, (unsigned)g_lazy_faults);
	if (!ok)
		g_lazy_size = 0;
	else
		*(volatile uint32_t *)(uintptr_t)(g_lazy_base + size - 2u * GRANULE) = 0;
	return ok;
}

void gow_host_lazy_log(void)
{
	if (g_lazy_size)
		xsdk_log_write("gow: lazy memory: %u of %u MB of the games' heap have RAM, %u faults taken, %u failed",
			(unsigned)(gow_host_lazy_bytes() >> 20), (unsigned)(g_lazy_size >> 20), (unsigned)g_lazy_faults, (unsigned)g_lazy_failed);
}

#else

#define _GNU_SOURCE
#include <sys/mman.h>

void *gow_host_reserve(uint32_t size)
{
	void *p = mmap(0, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	return p == MAP_FAILED ? 0 : p;
}

void *gow_host_reserve_at(void *address, uint32_t size)
{
	void *p = mmap(address, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	return p == MAP_FAILED ? 0 : p;
}

bool gow_host_commit(void *address, uint32_t size)
{
	return mprotect(address, size, PROT_READ | PROT_WRITE) == 0;
}

void gow_host_release(void *address, uint32_t size)
{
	munmap(address, size);
}

bool gow_host_lazy_start(void *base, uint32_t size) { (void)base; (void)size; return false; }
bool gow_host_lazy_on(void) { return false; }
bool gow_host_lazy_touch(const void *address, uint32_t size) { (void)address; (void)size; return true; }
bool gow_host_resident(const void *address) { (void)address; return true; }
uint32_t gow_host_lazy_bytes(void) { return 0; }
void gow_host_lazy_log(void) {}

#endif
