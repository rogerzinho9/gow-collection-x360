#ifndef GOW_GUEST_MEMORY_H
#define GOW_GUEST_MEMORY_H

/* Etapa 2: the Vita guest address space on Xbox 360.
 *
 * The recompiled code addresses guest memory with 32-bit Vita addresses. On a 64-bit PC the Nativ runtime backs them
 * with one 4 GiB arena (host = base + a); an Xbox 360 title has 767 MB of address space and ~470 MB of RAM, so here the
 * guest space is one window of it, [GOW_GUEST_WINDOW, + GOW_GUEST_WINDOW_SIZE), on one reserved host block at a fixed place:
 *
 *     host = a + GOW_GUEST_DELTA
 *
 * (it was a table of 256 slices of 16 MiB: every load and store of the recompiled code first loaded its slice's delta,
 * a chained load and five instructions more on the in-order Xenon). Regions are ranges of the window; an address outside
 * it lands where the title has nothing (0 at 0x90000000). Guest memory keeps the Vita's byte order (little-endian); rt.h
 * swaps on the big-endian host.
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

/* Guest layout. The images are where VitaRecompiler/Nativ link GoW; the variable slots, which it puts at 0xfff00000
 * (analyze.py: 0x1000 bytes for each imported variable), are moved into the window: tools/vfp_big_endian.py changes the
 * code's only references (movt #0xfff0, the stack guard's address) and gow_vita_load_image the images' tables. The heap
 * is where Nativ's runtime puts memory blocks, thread stacks and host-made objects. */
#define GOW_GUEST_LINKED_VAR_BASE 0xfff00000u
#define GOW_GUEST_VAR_BASE 0x80f00000u
#define GOW_GUEST_VAR_SIZE 0x00080000u
#define GOW_GUEST_IMAGE_BASE 0x81000000u
#define GOW_GUEST_HEAP_BASE 0x83000000u
#define GOW_GUEST_HEAP_MAX 0x14000000u
#define GOW_GUEST_DISPLAY_BASE 0x97000000u
#define GOW_GUEST_WINDOW GOW_GUEST_VAR_BASE
#define GOW_GUEST_WINDOW_SIZE 0x17000000u

typedef struct {
	const char *name;
	uint32_t base;          /* guest address */
	uint32_t size;          /* bytes reserved */
	uint32_t committed;     /* bytes from base backed by RAM */
	uint8_t *host;
} GowGuestRegion;

/* Reserves the window. Idempotent. */
bool gow_guest_memory_init(void);
void gow_guest_memory_shutdown(void);

/* Takes [base, base + size) of the window; commit_bytes of it (rounded up to 64 KiB) are backed by RAM now, zeroed.
 * Fails if the range leaves the window, or a slice it touches already belongs to another region. */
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
