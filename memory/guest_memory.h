#ifndef GOW_GUEST_MEMORY_H
#define GOW_GUEST_MEMORY_H

/* Etapa 2: the Vita guest address space on Xbox 360.
 *
 * The recompiled code addresses guest memory with 32-bit Vita addresses. On a 64-bit PC the Nativ runtime backs them
 * with one 4 GiB arena (host = base + a); an Xbox 360 title has 767 MB of address space and ~470 MB of RAM, so here the
 * guest space is a table of 256 slices of 16 MiB:
 *
 *     host = gow_guest_slice[a >> 24] + a
 *
 * A region maps a guest range onto one contiguous host block; every slice it touches gets the same delta, so an access
 * that runs from one slice into the next stays in the block. A slice belongs to at most one region. Slices no region
 * maps point into a reserved, never-committed trap block, so a stray guest access faults at once instead of
 * corrupting host memory. Guest memory keeps the Vita's byte order (little-endian); rt.h swaps on the big-endian host.
 *
 * Host pages are reserved up front and committed on demand, so a large guest heap costs RAM only as it is used. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GOW_GUEST_SLICE_SHIFT 24u
#define GOW_GUEST_SLICE_SIZE (1u << GOW_GUEST_SLICE_SHIFT)
#define GOW_GUEST_SLICE_COUNT 256u

/* Guest layout. The image and variable-slot addresses are the ones VitaRecompiler/Nativ link GoW against
 * (analyze.py: imported variables get 0x1000-byte slots from 0xfff00000); the heap is where Nativ's runtime puts memory
 * blocks, thread stacks and host-made objects. */
#define GOW_GUEST_HEAP_BASE 0x10000000u
#define GOW_GUEST_IMAGE_BASE 0x81000000u
#define GOW_GUEST_VAR_BASE 0xfff00000u
#define GOW_GUEST_VAR_SIZE 0x00080000u

extern uintptr_t gow_guest_slice[GOW_GUEST_SLICE_COUNT];

typedef struct {
	const char *name;
	uint32_t base;          /* guest address */
	uint32_t size;          /* bytes reserved */
	uint32_t committed;     /* bytes from base backed by RAM */
	uint8_t *host;
} GowGuestRegion;

/* Reserves the trap block and points every slice at it. Idempotent. */
bool gow_guest_memory_init(void);
void gow_guest_memory_shutdown(void);

/* Reserves [base, base + size) and maps it; commit_bytes of it (rounded up to 64 KiB) are backed by RAM now, zeroed.
 * Fails if the range wraps, or a slice it touches already belongs to another region. */
const GowGuestRegion *gow_guest_region_create(const char *name, uint32_t base, uint32_t size, uint32_t commit_bytes);
/* Backs [region base, region base + bytes) with RAM. */
bool gow_guest_region_commit(const GowGuestRegion *region, uint32_t bytes);
const GowGuestRegion *gow_guest_region_find(uint32_t address);

/* true if [address, address + length) lies in committed memory of one region. */
bool gow_guest_range_valid(uint32_t address, uint32_t length);
/* Host pointer for a validated range, or 0. */
void *gow_guest_host_ptr(uint32_t address, uint32_t length);
bool gow_guest_write(uint32_t address, const void *source, uint32_t length);
bool gow_guest_read(void *destination, uint32_t address, uint32_t length);

/* The guest heap: a thread-safe bump allocator over a region at GOW_GUEST_HEAP_BASE that commits as it grows.
 * Returns a guest address (16-byte aligned at least), or 0 when the budget is exhausted. Freeing comes with the Vita
 * memory-block HLE (Etapa 3). */
bool gow_guest_heap_init(uint32_t size_bytes);
uint32_t gow_guest_alloc(uint32_t size, uint32_t align);
/* The same with only its first commit_bytes committed (zeroed); the rest stays reserved: touching it faults. */
uint32_t gow_guest_alloc_ex(uint32_t size, uint32_t align, uint32_t commit_bytes);
/* Gives back a block from gow_guest_alloc (its size as asked); the space is reused by later allocations. */
void gow_guest_free(uint32_t address, uint32_t size);
uint32_t gow_guest_heap_used(void);

/* Bytes of RAM committed for guest memory, all regions. */
uint32_t gow_guest_committed_bytes(void);
void gow_guest_memory_log(void);

#ifdef __cplusplus
}
#endif

#endif
