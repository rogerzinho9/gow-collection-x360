#ifndef GOW_HOST_PAGES_H
#define GOW_HOST_PAGES_H

/* Host virtual memory under guest memory: reserve address space without RAM, then commit pieces of it.
 * Xbox 360: NtAllocateVirtualMemory / NtFreeVirtualMemory (xsdk). Elsewhere (host-side tests): mmap/mprotect. */

#include <stdbool.h>
#include <stdint.h>

#define GOW_HOST_COMMIT_GRANULE 0x10000u

/* Reserved, inaccessible address space; 0 on failure. */
void *gow_host_reserve(uint32_t size);
/* The same at a given place (a multiple of 64 KiB); 0 when it's taken. */
void *gow_host_reserve_at(void *address, uint32_t size);
/* Makes [address, address + size) read/write, zero-filled. address/size multiples of GOW_HOST_COMMIT_GRANULE. */
bool gow_host_commit(void *address, uint32_t size);
void gow_host_release(void *address, uint32_t size);

/* Pages of a reserved range given RAM when first touched (the console only): the games reserve ~310 MB in large blocks
 * and use about 185, and the console keeps RAM for every committed page. gow_host_lazy_start tries the kernel's exception
 * handler with a fault of its own, checking that it resumes with the registers whole, and says whether it may be used;
 * then every first touch inside [base, base + size) commits its 64 KiB. The kernel's own accesses (file reads) don't go
 * through it: gow_host_lazy_touch first. */
bool gow_host_lazy_start(void *base, uint32_t size);
bool gow_host_lazy_on(void);
bool gow_host_lazy_touch(const void *address, uint32_t size);
/* whether the 64 KiB holding address has RAM (true where pages aren't given lazily) */
bool gow_host_resident(const void *address);
void gow_host_lazy_log(void);
uint32_t gow_host_lazy_bytes(void); /* given RAM so far, inside the range */

#endif
