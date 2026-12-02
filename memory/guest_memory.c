#include "guest_memory.h"

#include <pthread.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "host_pages.h"
#include "xsdk/log.h"

#define MAX_REGIONS 16u
/* The trap block: one slice and a little more, reserved and never committed. */
#define TRAP_SIZE (GOW_GUEST_SLICE_SIZE + GOW_HOST_COMMIT_GRANULE)

uintptr_t gow_guest_slice[GOW_GUEST_SLICE_COUNT];

static GowGuestRegion g_regions[MAX_REGIONS];
static unsigned g_region_count;
static signed char g_slice_owner[GOW_GUEST_SLICE_COUNT]; /* region index, -1 unmapped */
static uint8_t *g_trap;
static bool g_initialized;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static const GowGuestRegion *g_heap;
static uint32_t g_heap_commit_bytes; /* committed by allocations (granules, a page counted once per commit) */
static uint32_t g_heap_top;

static uint32_t round_up(uint32_t v, uint32_t to)
{
	return (v + to - 1u) & ~(to - 1u);
}

bool gow_guest_memory_init(void)
{
	if (g_initialized)
		return true;
	g_trap = (uint8_t *)gow_host_reserve(TRAP_SIZE);
	if (!g_trap) {
		xsdk_log_write("gow: guest memory: could not reserve the trap block");
		return false;
	}
	for (uint32_t s = 0; s < GOW_GUEST_SLICE_COUNT; ++s) {
		g_slice_owner[s] = -1;
		gow_guest_slice[s] = (uintptr_t)g_trap - ((uintptr_t)s << GOW_GUEST_SLICE_SHIFT);
	}
	g_region_count = 0;
	g_heap = 0;
	g_heap_top = 0;
	g_initialized = true;
	xsdk_log_write("gow: guest memory: %u slices of %u MiB, trap block at %p", GOW_GUEST_SLICE_COUNT,
		GOW_GUEST_SLICE_SIZE >> 20, (void *)g_trap);
	return true;
}

void gow_guest_memory_shutdown(void)
{
	if (!g_initialized)
		return;
	for (unsigned i = 0; i < g_region_count; ++i)
		gow_host_release(g_regions[i].host, g_regions[i].size);
	gow_host_release(g_trap, TRAP_SIZE);
	memset(g_regions, 0, sizeof g_regions);
	g_region_count = 0;
	g_heap = 0;
	g_trap = 0;
	g_initialized = false;
}

static bool commit_locked(GowGuestRegion *r, uint32_t bytes)
{
	if (bytes > r->size)
		return false;
	uint32_t want = round_up(bytes, GOW_HOST_COMMIT_GRANULE);
	if (want > r->size)
		want = r->size;
	if (want <= r->committed)
		return true;
	if (!gow_host_commit(r->host + r->committed, want - r->committed)) {
		xsdk_log_write("gow: guest memory: commit of %s to %u KiB failed", r->name, (unsigned)(want >> 10));
		return false;
	}
	r->committed = want;
	return true;
}

const GowGuestRegion *gow_guest_region_create(const char *name, uint32_t base, uint32_t size, uint32_t commit_bytes)
{
	if (!g_initialized || size == 0 || (uint64_t)base + size > 0x100000000ull)
		return 0;
	size = round_up(size, GOW_HOST_COMMIT_GRANULE);
	if ((uint64_t)base + size > 0x100000000ull)
		return 0;

	pthread_mutex_lock(&g_lock);
	GowGuestRegion *r = 0;
	uint32_t first = base >> GOW_GUEST_SLICE_SHIFT, last = (base + size - 1u) >> GOW_GUEST_SLICE_SHIFT;
	if (g_region_count >= MAX_REGIONS)
		goto out;
	for (uint32_t s = first; s <= last; ++s) {
		if (g_slice_owner[s] >= 0) {
			xsdk_log_write("gow: guest memory: %s at 0x%08X overlaps slice 0x%02X of %s", name, (unsigned)base,
				(unsigned)s, g_regions[g_slice_owner[s]].name);
			goto out;
		}
	}
	uint8_t *host = (uint8_t *)gow_host_reserve(size);
	if (!host) {
		xsdk_log_write("gow: guest memory: could not reserve %u KiB for %s", (unsigned)(size >> 10), name);
		goto out;
	}
	r = &g_regions[g_region_count];
	*r = (GowGuestRegion){.name = name, .base = base, .size = size, .committed = 0, .host = host};
	if (!commit_locked(r, commit_bytes)) {
		gow_host_release(host, size);
		r = 0;
		goto out;
	}
	for (uint32_t s = first; s <= last; ++s) {
		g_slice_owner[s] = (signed char)g_region_count;
		gow_guest_slice[s] = (uintptr_t)host - (uintptr_t)base;
	}
	g_region_count++;
	xsdk_log_write("gow: guest memory: %-10s 0x%08X-0x%08X -> host %p (%u KiB reserved, %u KiB committed)", name,
		(unsigned)base, (unsigned)(base + size - 1u), (void *)host, (unsigned)(size >> 10),
		(unsigned)(r->committed >> 10));
out:
	pthread_mutex_unlock(&g_lock);
	return r;
}

bool gow_guest_region_commit(const GowGuestRegion *region, uint32_t bytes)
{
	if (!region)
		return false;
	pthread_mutex_lock(&g_lock);
	bool ok = commit_locked((GowGuestRegion *)region, bytes);
	pthread_mutex_unlock(&g_lock);
	return ok;
}

const GowGuestRegion *gow_guest_region_find(uint32_t address)
{
	if (!g_initialized)
		return 0;
	int owner = g_slice_owner[address >> GOW_GUEST_SLICE_SHIFT];
	if (owner < 0)
		return 0;
	const GowGuestRegion *r = &g_regions[owner];
	return address - r->base < r->size ? r : 0;
}

bool gow_guest_range_valid(uint32_t address, uint32_t length)
{
	const GowGuestRegion *r = gow_guest_region_find(address);
	if (!r)
		return false;
	uint32_t offset = address - r->base;
	return length <= r->committed && offset <= r->committed - length;
}

void *gow_guest_host_ptr(uint32_t address, uint32_t length)
{
	if (!gow_guest_range_valid(address, length ? length : 1u))
		return 0;
	void *p = (void *)(gow_guest_slice[address >> GOW_GUEST_SLICE_SHIFT] + (uintptr_t)address);
	/* (file reads and writes: the kernel touches it, not through the fault handler) */
	return gow_host_lazy_touch(p, length) ? p : 0;
}

bool gow_guest_write(uint32_t address, const void *source, uint32_t length)
{
	void *p = gow_guest_host_ptr(address, length);
	if (!p)
		return false;
	memcpy(p, source, length);
	return true;
}

bool gow_guest_read(void *destination, uint32_t address, uint32_t length)
{
	const void *p = gow_guest_host_ptr(address, length);
	if (!p)
		return false;
	memcpy(destination, p, length);
	return true;
}

bool gow_guest_heap_init(uint32_t size_bytes)
{
	if (g_heap)
		return true;
	g_heap = gow_guest_region_create("heap", GOW_GUEST_HEAP_BASE, size_bytes, 0);
	g_heap_top = GOW_GUEST_HEAP_BASE;
	if (g_heap)
		gow_host_lazy_start(g_heap->host, g_heap->size);
	return g_heap != 0;
}

/* freed ranges of the heap, sorted by address and merged with their neighbours; allocations look here first */
#define GOW_FREE_RANGES 2048
static struct {
	uint32_t base, size;
} g_free[GOW_FREE_RANGES];
static unsigned g_free_count;
static uint64_t g_free_bytes;

static void free_remove(unsigned i)
{
	g_free_bytes -= g_free[i].size;
	memmove(&g_free[i], &g_free[i + 1], (g_free_count - i - 1u) * sizeof g_free[0]);
	--g_free_count;
}

/* the range [a, a + n) back into the list (lock held) */
static void free_insert(uint32_t a, uint32_t n)
{
	if (!n)
		return;
	unsigned i = 0;
	while (i < g_free_count && g_free[i].base < a)
		++i;
	/* merge with the one before and/or after */
	bool before = i > 0 && g_free[i - 1].base + g_free[i - 1].size == a;
	bool after = i < g_free_count && a + n == g_free[i].base;
	g_free_bytes += n;
	if (before && after) {
		g_free[i - 1].size += n + g_free[i].size;
		memmove(&g_free[i], &g_free[i + 1], (g_free_count - i - 1u) * sizeof g_free[0]);
		--g_free_count;
	} else if (before) {
		g_free[i - 1].size += n;
	} else if (after) {
		g_free[i].base = a;
		g_free[i].size += n;
	} else if (g_free_count < GOW_FREE_RANGES) {
		memmove(&g_free[i + 1], &g_free[i], (g_free_count - i) * sizeof g_free[0]);
		g_free[i].base = a;
		g_free[i].size = n;
		++g_free_count;
	} else {
		g_free_bytes -= n; /* the list is full: this range is lost */
	}
}

#define LAZY_FROM (256u << 10)
/* commits [address, address + bytes) of the heap (whole granules; committing a committed page is harmless) */
static bool commit_range_locked(uint32_t address, uint32_t bytes)
{
	if (!bytes)
		return true;
	uint32_t start = (address - g_heap->base) & ~(GOW_HOST_COMMIT_GRANULE - 1u);
	uint32_t end = round_up(address + bytes - g_heap->base, GOW_HOST_COMMIT_GRANULE);
	if (end > g_heap->size)
		end = g_heap->size;
	/* a large block's pages get RAM as they're touched (host_pages.h); the small ones, threads' stacks and the like, now */
	bool ok = !gow_host_lazy_on() ? gow_host_commit(g_heap->host + start, end - start) :
		bytes >= LAZY_FROM || gow_host_lazy_touch(g_heap->host + start, end - start);
	if (!ok) {
		xsdk_log_write("gow: guest heap: commit of 0x%08X +%u KiB failed", (unsigned)(g_heap->base + start),
			(unsigned)((end - start) >> 10));
		return false;
	}
	if (end > g_heap->committed)
		((GowGuestRegion *)g_heap)->committed = end;
	g_heap_commit_bytes += end - start;
	return true;
}

uint32_t gow_guest_alloc(uint32_t size, uint32_t align)
{
	return gow_guest_alloc_ex(size, align, size);
}

uint32_t gow_guest_alloc_ex(uint32_t size, uint32_t align, uint32_t commit_bytes)
{
	if (!g_heap || size == 0)
		return 0;
#if !defined(__PPC__) && !defined(__powerpc__)
	{
		static int trace = -1;
		if (trace < 0)
			trace = getenv("GOW_TRACE_ALLOC") != 0;
		if (trace)
			fprintf(stderr, "alloc %u from %ld\n", (unsigned)size, (long)((char *)__builtin_return_address(0) - (char *)&gow_guest_alloc));
	}
#endif
	if (align < 16u)
		align = 16u;
	if (align & (align - 1u))
		return 0;
	size = (size + 15u) & ~15u;
	pthread_mutex_lock(&g_lock);
	uint32_t result = 0;
	/* first fit among the freed ranges (already committed); what is left over on either side stays free */
	for (unsigned i = 0; i < g_free_count; ++i) {
		uint32_t b = g_free[i].base, n = g_free[i].size;
		uint32_t a = (b + align - 1u) & ~(align - 1u);
		if (a < b || a - b > n || size > n - (a - b))
			continue;
		free_remove(i);
		free_insert(b, a - b);
		free_insert(a + size, (b + n) - (a + size));
		result = a;
		break;
	}
	if (commit_bytes > size)
		commit_bytes = size;
	if (result) {
		/* callers count on zeroed memory, as fresh pages are (the heap is one host mapping); a freed range may lie in a
		 * block that was committed only in part */
		if (!commit_range_locked(result, commit_bytes)) {
			free_insert(result, size);
			result = 0;
		} else {
			/* (what has no RAM yet comes zeroed when it gets it) */
			uint8_t *p = (uint8_t *)g_heap->host + (result - g_heap->base), *e = p + commit_bytes;
			while (p < e) {
				uint32_t n = GOW_HOST_COMMIT_GRANULE - ((uint32_t)(p - (uint8_t *)g_heap->host) & (GOW_HOST_COMMIT_GRANULE - 1u));
				if (n > (uint32_t)(e - p))
					n = (uint32_t)(e - p);
				if (gow_host_resident(p))
					memset(p, 0, n);
				p += n;
			}
		}
	} else {
		uint32_t a = (g_heap_top + align - 1u) & ~(align - 1u);
		uint32_t end = g_heap->base + g_heap->size;
		/* only what the caller will touch is committed: the console takes physical memory for every committed page,
		 * and the games reserve far more than they use (the menu's 310 MB left the console 12 MB) */
		if (a >= g_heap_top && a <= end && size <= end - a && commit_range_locked(a, commit_bytes)) {
			free_insert(g_heap_top, a - g_heap_top); /* the alignment gap is usable later */
			g_heap_top = a + size;
			result = a;
		} else {
			xsdk_log_write("gow: guest heap exhausted: %u bytes asked, %u of %u KiB used (%u KiB free in %u ranges)",
				(unsigned)size, (unsigned)((g_heap_top - g_heap->base) >> 10), (unsigned)(g_heap->size >> 10),
				(unsigned)(g_free_bytes >> 10), g_free_count);
		}
	}
	pthread_mutex_unlock(&g_lock);
	return result;
}

void gow_guest_free(uint32_t address, uint32_t size)
{
	if (!g_heap || !address || !size)
		return;
	size = (size + 15u) & ~15u;
	if (address < g_heap->base || address + size > g_heap_top)
		return;
	pthread_mutex_lock(&g_lock);
	if (address + size == g_heap_top) {
		/* the last block: the top comes down (and swallows a free range just below) */
		g_heap_top = address;
		if (g_free_count && g_free[g_free_count - 1u].base + g_free[g_free_count - 1u].size == g_heap_top) {
			g_heap_top = g_free[g_free_count - 1u].base;
			free_remove(g_free_count - 1u);
		}
	} else {
		free_insert(address, size);
	}
	pthread_mutex_unlock(&g_lock);
}

uint32_t gow_guest_heap_used(void)
{
	return g_heap ? g_heap_top - g_heap->base : 0;
}

uint32_t gow_guest_committed_bytes(void)
{
	uint32_t total = 0;
	for (unsigned i = 0; i < g_region_count; ++i)
		total += g_regions[i].committed;
	return total;
}

void gow_guest_memory_log(void)
{
	for (unsigned i = 0; i < g_region_count; ++i)
		xsdk_log_write("gow: guest memory: %-10s 0x%08X +%u KiB, %u KiB committed", g_regions[i].name,
			(unsigned)g_regions[i].base, (unsigned)(g_regions[i].size >> 10),
			(unsigned)(g_regions[i].committed >> 10));
	xsdk_log_write("gow: guest memory: %u KiB committed in all, heap %u KiB used",
		(unsigned)(gow_guest_committed_bytes() >> 10), (unsigned)(gow_guest_heap_used() >> 10));
}
